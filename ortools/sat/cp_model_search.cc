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

#include "ortools/sat/cp_model_search.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <numeric>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/random/distributions.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"
#include "ortools/base/types.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_mapping.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/integer_search.h"
#include "ortools/sat/linear_propagation.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_trail.h"
#include "ortools/sat/util.h"
#include "ortools/util/logging.h"
#include "ortools/util/saturated_arithmetic.h"
#include "ortools/util/sort.h"
#include "ortools/util/strong_integers.h"

namespace operations_research {
namespace sat {

CpModelView::CpModelView(Model* model)
    : mapping_(*model->GetOrCreate<CpModelMapping>()),
      boolean_assignment_(model->GetOrCreate<Trail>()->Assignment()),
      integer_trail_(*model->GetOrCreate<IntegerTrail>()),
      integer_encoder_(*model->GetOrCreate<IntegerEncoder>()),
      random_(*model->GetOrCreate<ModelRandomGenerator>()) {}

int CpModelView::NumVariables() const { return mapping_.NumProtoVariables(); }

bool CpModelView::IsFixed(int var) const {
  if (mapping_.IsBoolean(var)) {
    return boolean_assignment_.VariableIsAssigned(
        mapping_.Literal(var).Variable());
  } else if (mapping_.IsInteger(var)) {
    return integer_trail_.IsFixed(mapping_.Integer(var));
  }
  return true;  // Default.
}

int64_t CpModelView::Min(int var) const {
  if (mapping_.IsBoolean(var)) {
    const Literal l = mapping_.Literal(var);
    return boolean_assignment_.LiteralIsTrue(l) ? 1 : 0;
  } else if (mapping_.IsInteger(var)) {
    return integer_trail_.LowerBound(mapping_.Integer(var)).value();
  }
  return 0;  // Default.
}

int64_t CpModelView::Max(int var) const {
  if (mapping_.IsBoolean(var)) {
    const Literal l = mapping_.Literal(var);
    return boolean_assignment_.LiteralIsFalse(l) ? 0 : 1;
  } else if (mapping_.IsInteger(var)) {
    return integer_trail_.UpperBound(mapping_.Integer(var)).value();
  }
  return 0;  // Default.
}

BooleanOrIntegerLiteral CpModelView::GreaterOrEqual(int var,
                                                    int64_t value) const {
  DCHECK(!IsFixed(var));
  BooleanOrIntegerLiteral result;
  if (mapping_.IsBoolean(var)) {
    DCHECK(value == 0 || value == 1);
    if (value == 1) {
      result.boolean_literal_index = mapping_.Literal(var).Index();
    }
  } else if (mapping_.IsInteger(var)) {
    result.integer_literal = IntegerLiteral::GreaterOrEqual(
        mapping_.Integer(var), IntegerValue(value));
  }
  return result;
}

BooleanOrIntegerLiteral CpModelView::LowerOrEqual(int var,
                                                  int64_t value) const {
  DCHECK(!IsFixed(var));
  BooleanOrIntegerLiteral result;
  if (mapping_.IsBoolean(var)) {
    DCHECK(value == 0 || value == 1);
    if (value == 0) {
      result.boolean_literal_index = mapping_.Literal(var).NegatedIndex();
    }
  } else if (mapping_.IsInteger(var)) {
    result.integer_literal = IntegerLiteral::LowerOrEqual(mapping_.Integer(var),
                                                          IntegerValue(value));
  }
  return result;
}

BooleanOrIntegerLiteral CpModelView::MedianValue(int var) const {
  DCHECK(!IsFixed(var));
  BooleanOrIntegerLiteral result;
  if (mapping_.IsBoolean(var)) {
    result.boolean_literal_index = mapping_.Literal(var).NegatedIndex();
  } else if (mapping_.IsInteger(var)) {
    const IntegerVariable variable = mapping_.Integer(var);
    const std::vector<ValueLiteralPair> encoding =
        integer_encoder_.FullDomainEncoding(variable);

    // 5 values -> returns the second.
    // 4 values -> returns the second too.
    // Array is 0 based.
    const int target = (static_cast<int>(encoding.size()) + 1) / 2 - 1;
    result.boolean_literal_index = encoding[target].literal.Index();
  }
  return result;
}

BooleanOrIntegerLiteral CpModelView::RandomSplit(int var, int64_t lb,
                                                 int64_t ub) const {
  DCHECK(!IsFixed(var));
  BooleanOrIntegerLiteral result;
  if (mapping_.IsBoolean(var)) {
    if (absl::Bernoulli(random_, 0.5)) {
      result.boolean_literal_index = mapping_.Literal(var).Index();
    } else {
      result.boolean_literal_index = mapping_.Literal(var).NegatedIndex();
    }
  } else if (mapping_.IsInteger(var)) {
    if (absl::Bernoulli(random_, 0.5)) {
      result.integer_literal = IntegerLiteral::LowerOrEqual(
          mapping_.Integer(var), IntegerValue(lb + (ub - lb) / 2));
    } else {
      result.integer_literal = IntegerLiteral::GreaterOrEqual(
          mapping_.Integer(var), IntegerValue(ub - (ub - lb) / 2));
    }
  }
  return result;
}

// Stores one variable and its strategy value.
struct VarValue {
  int ref;
  int64_t value;
};

namespace {

// TODO(user): Save this somewhere instead of recomputing it.
bool ModelHasSchedulingConstraints(const CpModelProto& cp_model_proto) {
  for (const ConstraintProto& ct : cp_model_proto.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kNoOverlap) return true;
    if (ct.constraint_case() == ConstraintProto::kCumulative) return true;
  }
  return false;
}

bool ModelHasReservoirConstraints(const CpModelProto& cp_model_proto) {
  for (const ConstraintProto& ct : cp_model_proto.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kReservoir &&
        !ct.reservoir().time_exprs().empty()) {
      return true;
    }
  }
  return false;
}

// Chronological, level-aware search heuristic for unexpanded reservoir
// constraints. At each decision, it computes the cumulative level profile of
// currently fixed present events and schedules the earliest unfixed event whose
// placement keeps the reservoir level within [min_level, max_level] (breaking
// ties by earliest deadline and proximity to the midpoint of the capacity
// range).
class ReservoirSearchHeuristicHelper {
 public:
  ReservoirSearchHeuristicHelper(const CpModelProto& cp_model_proto,
                                 Model* model)
      : assignment_(model->GetOrCreate<Trail>()->Assignment()),
        watcher_(model->GetOrCreate<GenericLiteralWatcher>()),
        integer_trail_(model->GetOrCreate<IntegerTrail>()),
        random_(model->GetOrCreate<ModelRandomGenerator>()),
        randomization_size_(
            std::max<int64_t>(1, model->GetOrCreate<SatParameters>()
                                     ->search_random_variable_pool_size())) {
    const auto* mapping = model->Get<CpModelMapping>();
    if (mapping == nullptr) return;

    for (const ConstraintProto& ct : cp_model_proto.constraints()) {
      if (ct.constraint_case() != ConstraintProto::kReservoir) continue;
      const ReservoirConstraintProto& proto = ct.reservoir();
      const int size = proto.time_exprs_size();
      if (size == 0) continue;

      ReservoirData data;
      data.enforcement_literals = mapping->Literals(ct.enforcement_literal());
      data.min_level = proto.min_level();
      data.max_level = proto.max_level();
      data.has_lb = data.min_level > kMinIntegerValue.value();
      data.has_ub = data.max_level < kMaxIntegerValue.value();
      data.has_finite_range = data.has_lb && data.has_ub;
      if (data.has_finite_range) {
        data.mid_level = std::midpoint(data.min_level, data.max_level);
      } else if (data.has_ub) {
        data.mid_level = data.max_level;
      } else if (data.has_lb) {
        data.mid_level = data.min_level;
      }
      data.events.reserve(size);
      for (int i = 0; i < size; ++i) {
        Event ev;
        ev.time = mapping->Affine(proto.time_exprs(i));
        ev.delta = mapping->Affine(proto.level_changes(i));
        if (!proto.active_literals().empty()) {
          const Literal lit = mapping->Literal(proto.active_literals(i));
          if (!assignment_.LiteralIsTrue(lit)) {
            ev.presence = lit.Index();
          }
        }
        data.events.push_back(ev);
      }
      data.unfixed_events.reserve(size);
      data.fixed_points.reserve(size);
      data.prefix_levels.reserve(size + 1);
      reservoirs_.push_back(std::move(data));
    }
  }

  BooleanOrIntegerLiteral NextDecision() {
    if (reservoirs_.empty()) return BooleanOrIntegerLiteral();

    const bool backtrack_since_last_call = !rev_is_in_dive_;
    watcher_->SetUntilNextBacktrack(&rev_is_in_dive_);
    if (backtrack_since_last_call) {
      for (ReservoirData& r : reservoirs_) {
        r.initialized = false;
      }
    }

    for (ReservoirData& r : reservoirs_) {
      bool enforced = true;
      for (const Literal lit : r.enforcement_literals) {
        if (!assignment_.LiteralIsTrue(lit)) {
          enforced = false;
          break;
        }
      }
      if (!enforced) continue;

      if (!r.initialized) {
        RebuildState(&r);
      } else {
        UpdateStateInDive(&r);
      }
      if (r.unfixed_events.empty()) continue;

      const int pool_limit = static_cast<int>(
          std::min<int64_t>(randomization_size_, r.unfixed_events.size()));
      std::vector<Candidate> top_decisions;
      top_decisions.reserve(pool_limit);
      for (const int e : r.unfixed_events) {
        const Event& ev = r.events[e];
        const bool is_optional =
            ev.presence != kNoLiteralIndex &&
            !assignment_.LiteralIsAssigned(Literal(ev.presence));
        const IntegerValue t_lb = is_optional
                                      ? integer_trail_->ConditionalLowerBound(
                                            Literal(ev.presence), ev.time)
                                      : integer_trail_->LowerBound(ev.time);
        const IntegerValue t_ub = is_optional
                                      ? integer_trail_->ConditionalUpperBound(
                                            Literal(ev.presence), ev.time)
                                      : integer_trail_->UpperBound(ev.time);
        const IntegerValue d_lb = integer_trail_->LowerBound(ev.delta);
        const IntegerValue d_ub = integer_trail_->UpperBound(ev.delta);
        const bool time_is_fixed = !is_optional && t_lb == t_ub;

        const int idx = PrefixIndexAt(r, t_lb);
        auto [feas_lb, feas_ub] = FeasibleDemandBounds(
            r, r.prefix_levels[idx], d_lb.value(), d_ub.value());
        IntegerValue t_ok = t_lb;
        int ok_idx = idx;

        // If infeasible across [t_lb, +inf), binary search for the earliest
        // fixed profile timestamp <= t_ub where the suffix becomes feasible
        // (feas_ub - feas_lb is monotonically non-decreasing in index).
        if (feas_lb > feas_ub && !time_is_fixed) {
          int lo = idx + 1;
          int hi = static_cast<int>(r.prefix_levels.size());
          while (lo < hi) {
            const int mid = lo + (hi - lo) / 2;
            const auto [mid_lb, mid_ub] = FeasibleDemandBounds(
                r, r.prefix_levels[mid], d_lb.value(), d_ub.value());
            if (mid_lb <= mid_ub) {
              hi = mid;
            } else {
              lo = mid + 1;
            }
          }
          if (lo < static_cast<int>(r.prefix_levels.size()) &&
              r.prefix_levels[lo].time <= t_ub) {
            ok_idx = lo;
            t_ok = r.prefix_levels[lo].time;
            std::tie(feas_lb, feas_ub) = FeasibleDemandBounds(
                r, r.prefix_levels[lo], d_lb.value(), d_ub.value());
          }
        }

        const bool feasible = feas_lb <= feas_ub;
        const int64_t cur_level = r.prefix_levels[ok_idx].level;
        int64_t d_est = 0;
        if (feasible) {
          int64_t target = r.mid_level;
          if (!AddIntoOverflow(-cur_level, &target)) {
            d_est = std::clamp(target, feas_lb, feas_ub);
          } else {
            d_est = feas_lb;
          }
        } else if (d_lb == d_ub || d_lb > 0) {
          d_est = d_lb.value();
        } else if (d_ub < 0) {
          d_est = d_ub.value();
        }

        int64_t next_level = cur_level;
        const bool overflow = AddIntoOverflow(d_est, &next_level);
        uint64_t dist_to_mid = 0;
        if (!overflow && r.has_finite_range) {
          dist_to_mid = next_level >= r.mid_level
                            ? static_cast<uint64_t>(next_level) -
                                  static_cast<uint64_t>(r.mid_level)
                            : static_cast<uint64_t>(r.mid_level) -
                                  static_cast<uint64_t>(next_level);
        }

        Candidate cand;
        cand.infeasible = !feasible;
        cand.not_time_fixed = !time_is_fixed;
        cand.t_ok = t_ok;
        cand.t_ub = t_ub;
        cand.dist_to_mid = dist_to_mid;
        cand.noise =
            randomization_size_ > 1 ? absl::Uniform(*random_, 0.0, 1.0) : 0.0;
        cand.event = e;
        cand.cur_level = cur_level;
        cand.feas_lb = feas_lb;
        cand.feas_ub = feas_ub;

        if (static_cast<int>(top_decisions.size()) < pool_limit) {
          top_decisions.push_back(cand);
          std::push_heap(top_decisions.begin(), top_decisions.end());
        } else if (cand < top_decisions.front()) {
          std::pop_heap(top_decisions.begin(), top_decisions.end());
          top_decisions.back() = cand;
          std::push_heap(top_decisions.begin(), top_decisions.end());
        }
      }

      if (top_decisions.empty()) continue;
      const Candidate best =
          top_decisions.size() == 1
              ? top_decisions.front()
              : top_decisions[absl::Uniform(
                    *random_, 0, static_cast<int>(top_decisions.size()))];
      const Event& ev = r.events[best.event];
      if (ev.presence != kNoLiteralIndex &&
          !assignment_.LiteralIsAssigned(Literal(ev.presence))) {
        return BooleanOrIntegerLiteral(best.infeasible
                                           ? Literal(ev.presence).Negated()
                                           : Literal(ev.presence));
      }
      if (!integer_trail_->IsFixed(ev.time)) {
        const IntegerValue t_lb = integer_trail_->LowerBound(ev.time);
        if (best.t_ok > t_lb) {
          return BooleanOrIntegerLiteral(ev.time.GreaterOrEqual(best.t_ok));
        }
        return BooleanOrIntegerLiteral(ev.time.LowerOrEqual(t_lb));
      }
      if (!integer_trail_->IsFixed(ev.delta)) {
        const IntegerValue d_lb = integer_trail_->LowerBound(ev.delta);
        const IntegerValue d_ub = integer_trail_->UpperBound(ev.delta);
        const int64_t lo =
            best.feas_lb <= best.feas_ub ? best.feas_lb : d_lb.value();
        const int64_t hi =
            best.feas_lb <= best.feas_ub ? best.feas_ub : d_ub.value();
        int64_t target = r.mid_level;
        if (AddIntoOverflow(-best.cur_level, &target)) {
          target = lo;
        }
        int64_t chosen = std::clamp(target, lo, hi);
        if (randomization_size_ > 1 && lo < hi &&
            absl::Bernoulli(*random_, 0.5)) {
          chosen = absl::Uniform(absl::IntervalClosed, *random_, lo, hi);
        }
        const IntegerValue clamped(chosen);
        if (clamped >= d_ub) {
          return BooleanOrIntegerLiteral(ev.delta.GreaterOrEqual(d_ub));
        }
        return BooleanOrIntegerLiteral(ev.delta.LowerOrEqual(clamped));
      }
    }
    return BooleanOrIntegerLiteral();
  }

 private:
  struct Event {
    AffineExpression time;
    AffineExpression delta;
    LiteralIndex presence = kNoLiteralIndex;
  };

  struct FixedPoint {
    IntegerValue time;
    int64_t delta;
    bool operator<(const FixedPoint& other) const { return time < other.time; }
  };

  struct PrefixEntry {
    IntegerValue time;
    int64_t level;
    int64_t suffix_min;
    int64_t suffix_max;
  };

  struct ReservoirData {
    std::vector<Literal> enforcement_literals;
    int64_t min_level = 0;
    int64_t max_level = 0;
    int64_t mid_level = 0;
    bool has_lb = false;
    bool has_ub = false;
    bool has_finite_range = false;
    bool initialized = false;
    std::vector<Event> events;
    std::vector<int> unfixed_events;
    std::vector<FixedPoint> fixed_points;
    std::vector<PrefixEntry> prefix_levels;
  };

  struct Candidate {
    bool infeasible = true;
    bool not_time_fixed = true;
    IntegerValue t_ok = kMaxIntegerValue;
    IntegerValue t_ub = kMaxIntegerValue;
    uint64_t dist_to_mid = 0;
    double noise = 0.0;
    int event = -1;
    int64_t cur_level = 0;
    int64_t feas_lb = 0;
    int64_t feas_ub = 0;

    bool operator<(const Candidate& other) const {
      return std::tie(infeasible, not_time_fixed, t_ok, t_ub, dist_to_mid,
                      noise) < std::tie(other.infeasible, other.not_time_fixed,
                                        other.t_ok, other.t_ub,
                                        other.dist_to_mid, other.noise);
    }
  };

  bool IsAbsent(const Event& ev) const {
    return ev.presence != kNoLiteralIndex &&
           assignment_.LiteralIsFalse(Literal(ev.presence));
  }

  bool IsPresent(const Event& ev) const {
    return ev.presence == kNoLiteralIndex ||
           assignment_.LiteralIsTrue(Literal(ev.presence));
  }

  void RebuildPrefixLevels(ReservoirData* r) const {
    r->prefix_levels.clear();
    r->prefix_levels.push_back({kMinIntegerValue, 0, 0, 0});
    for (const FixedPoint& fp : r->fixed_points) {
      if (fp.time == r->prefix_levels.back().time) {
        r->prefix_levels.back().level += fp.delta;
      } else {
        const int64_t next = r->prefix_levels.back().level + fp.delta;
        r->prefix_levels.push_back({fp.time, next, next, next});
      }
    }
    int64_t s_min = r->prefix_levels.back().level;
    int64_t s_max = s_min;
    for (int i = static_cast<int>(r->prefix_levels.size()) - 1; i >= 0; --i) {
      s_min = std::min(s_min, r->prefix_levels[i].level);
      s_max = std::max(s_max, r->prefix_levels[i].level);
      r->prefix_levels[i].suffix_min = s_min;
      r->prefix_levels[i].suffix_max = s_max;
    }
  }

  void RebuildState(ReservoirData* r) const {
    r->unfixed_events.clear();
    r->fixed_points.clear();
    for (int e = 0; e < static_cast<int>(r->events.size()); ++e) {
      const Event& ev = r->events[e];
      if (IsAbsent(ev)) continue;
      if (IsPresent(ev) && integer_trail_->IsFixed(ev.time) &&
          integer_trail_->IsFixed(ev.delta)) {
        const int64_t d = integer_trail_->LowerBound(ev.delta).value();
        if (d != 0) {
          r->fixed_points.push_back({integer_trail_->LowerBound(ev.time), d});
        }
      } else {
        r->unfixed_events.push_back(e);
      }
    }
    std::sort(r->fixed_points.begin(), r->fixed_points.end());
    RebuildPrefixLevels(r);
    r->initialized = true;
  }

  void UpdateStateInDive(ReservoirData* r) const {
    bool added_fixed = false;
    int new_size = 0;
    for (const int e : r->unfixed_events) {
      const Event& ev = r->events[e];
      if (IsAbsent(ev)) continue;
      if (IsPresent(ev) && integer_trail_->IsFixed(ev.time) &&
          integer_trail_->IsFixed(ev.delta)) {
        const int64_t d = integer_trail_->LowerBound(ev.delta).value();
        if (d != 0) {
          r->fixed_points.push_back({integer_trail_->LowerBound(ev.time), d});
          added_fixed = true;
        }
        continue;
      }
      r->unfixed_events[new_size++] = e;
    }
    r->unfixed_events.resize(new_size);
    if (added_fixed) {
      IncrementalSort(r->fixed_points.begin(), r->fixed_points.end());
      RebuildPrefixLevels(r);
    }
  }

  int PrefixIndexAt(const ReservoirData& r, IntegerValue t) const {
    const auto it =
        std::upper_bound(r.prefix_levels.begin(), r.prefix_levels.end(), t,
                         [](IntegerValue value, const PrefixEntry& entry) {
                           return value < entry.time;
                         });
    DCHECK(it != r.prefix_levels.begin());
    return static_cast<int>(std::prev(it) - r.prefix_levels.begin());
  }

  // Returns [feas_lb, feas_ub] of demand values at `entry` that keep the entire
  // suffix [entry.time, +inf) within [r.min_level, r.max_level].
  std::pair<int64_t, int64_t> FeasibleDemandBounds(const ReservoirData& r,
                                                   const PrefixEntry& entry,
                                                   int64_t d_lb,
                                                   int64_t d_ub) const {
    int64_t feas_lb = d_lb;
    int64_t feas_ub = d_ub;
    if (r.has_lb) {
      int64_t req_lb = r.min_level;
      if (!AddIntoOverflow(-entry.suffix_min, &req_lb)) {
        feas_lb = std::max(feas_lb, req_lb);
      }
    }
    if (r.has_ub) {
      int64_t req_ub = r.max_level;
      if (!AddIntoOverflow(-entry.suffix_max, &req_ub)) {
        feas_ub = std::min(feas_ub, req_ub);
      }
    }
    return {feas_lb, feas_ub};
  }

  const VariablesAssignment& assignment_;
  GenericLiteralWatcher* watcher_;
  IntegerTrail* integer_trail_;
  ModelRandomGenerator* random_;
  const int64_t randomization_size_;
  bool rev_is_in_dive_ = false;
  std::vector<ReservoirData> reservoirs_;
};

std::function<BooleanOrIntegerLiteral()> ReservoirSearchHeuristic(
    const CpModelProto& cp_model_proto, Model* model) {
  auto* helper = model->TakeOwnership(
      new ReservoirSearchHeuristicHelper(cp_model_proto, model));
  return [helper]() { return helper->NextDecision(); };
}

void AddExtraSchedulingPropagators(SatParameters& new_params) {
  new_params.set_exploit_all_precedences(true);
  new_params.set_use_hard_precedences_in_cumulative(true);
  new_params.set_use_overload_checker_in_cumulative(true);
  new_params.set_use_strong_propagation_in_disjunctive(true);
  new_params.set_use_timetable_edge_finding_in_cumulative(true);
  new_params.set_use_conservative_scale_overload_checker(true);
  new_params.set_max_pairs_pairwise_reasoning_in_no_overlap_2d(5000);
  new_params.set_use_timetabling_in_no_overlap_2d(true);
  new_params.set_use_energetic_reasoning_in_no_overlap_2d(true);
  new_params.set_use_area_energetic_reasoning_in_no_overlap_2d(true);
  new_params.set_use_try_edge_reasoning_in_no_overlap_2d(true);
  new_params.set_no_overlap_2d_boolean_relations_limit(100);
}

void AddLightSchedulingPropagators(SatParameters& new_params) {
  new_params.set_exploit_all_precedences(true);
  new_params.set_use_area_energetic_reasoning_in_no_overlap_2d(true);
  new_params.set_use_energetic_reasoning_in_no_overlap_2d(true);
  new_params.set_use_hard_precedences_in_cumulative(true);
  new_params.set_use_overload_checker_in_cumulative(true);
  new_params.set_use_strong_propagation_in_disjunctive(true);
}

// We want a random tie breaking among variables with equivalent values.
struct NoisyInteger {
  int64_t value;
  double noise;

  friend auto operator<=>(const NoisyInteger&, const NoisyInteger&) = default;
};

}  // namespace

std::function<BooleanOrIntegerLiteral()> ConstructUserSearchStrategy(
    const CpModelProto& cp_model_proto, Model* model) {
  if (cp_model_proto.search_strategy().empty()) return nullptr;

  std::vector<DecisionStrategyProto> strategies;
  for (const DecisionStrategyProto& proto : cp_model_proto.search_strategy()) {
    strategies.push_back(proto);
  }
  const auto& view = *model->GetOrCreate<CpModelView>();
  const auto& parameters = *model->GetOrCreate<SatParameters>();
  auto* random = model->GetOrCreate<ModelRandomGenerator>();

  // Note that we copy strategies to keep the return function validity
  // independently of the life of the passed vector.
  return [&view, &parameters, random, strategies]() {
    for (const DecisionStrategyProto& strategy : strategies) {
      int candidate_ref = -1;
      int64_t candidate_value = kint64max;

      // TODO(user): Improve the complexity if this becomes an issue which
      // may be the case if we do a fixed_search.

      // To store equivalent variables in randomized search.
      const bool randomize_decision =
          parameters.search_random_variable_pool_size() > 1;
      TopN<int, NoisyInteger> top_variables(
          randomize_decision ? parameters.search_random_variable_pool_size()
                             : 1);

      for (const LinearExpressionProto& expr : strategy.exprs()) {
        const int var = expr.vars(0);
        if (view.IsFixed(var)) continue;

        int64_t coeff = expr.coeffs(0);
        int64_t offset = expr.offset();
        int64_t lb = view.Min(var);
        int64_t ub = view.Max(var);
        int ref = var;
        if (coeff < 0) {
          lb = -view.Max(var);
          ub = -view.Min(var);
          coeff = -coeff;
          ref = NegatedRef(var);
        }

        int64_t value(0);
        switch (strategy.variable_selection_strategy()) {
          case DecisionStrategyProto::CHOOSE_FIRST:
            break;
          case DecisionStrategyProto::CHOOSE_LOWEST_MIN:
            value = coeff * lb + offset;
            break;
          case DecisionStrategyProto::CHOOSE_HIGHEST_MAX:
            value = -(coeff * ub + offset);
            break;
          case DecisionStrategyProto::CHOOSE_MIN_DOMAIN_SIZE:
            // The size of the domain is not multiplied by the coeff.
            value = ub - lb + 1;
            break;
          case DecisionStrategyProto::CHOOSE_MAX_DOMAIN_SIZE:
            // The size of the domain is not multiplied by the coeff.
            value = -(ub - lb + 1);
            break;
          default:
            LOG(FATAL) << "Unknown VariableSelectionStrategy "
                       << strategy.variable_selection_strategy();
        }

        if (randomize_decision) {
          // We need to use -value as we want the minimum valued variables.
          // We add random noise to improve the entropy.
          const double noise = absl::Uniform(*random, 0., 1.0);
          top_variables.Add(ref, {-value, noise});
          candidate_value = std::min(candidate_value, value);
        } else if (value < candidate_value) {
          candidate_ref = ref;
          candidate_value = value;
        }

        // We can stop scanning if the variable selection strategy is to use the
        // first unbound variable and no randomization is needed.
        if (strategy.variable_selection_strategy() ==
                DecisionStrategyProto::CHOOSE_FIRST &&
            !randomize_decision) {
          break;
        }
      }

      // Check if one active variable has been found.
      if (candidate_value == kint64max) continue;

      // Pick the winner when decisions are randomized.
      if (randomize_decision) {
        const std::vector<int>& candidates = top_variables.UnorderedElements();
        candidate_ref = candidates[absl::Uniform(
            *random, 0, static_cast<int>(candidates.size()))];
      }

      DecisionStrategyProto::DomainReductionStrategy selection =
          strategy.domain_reduction_strategy();
      if (!RefIsPositive(candidate_ref)) {
        switch (selection) {
          case DecisionStrategyProto::SELECT_MIN_VALUE:
            selection = DecisionStrategyProto::SELECT_MAX_VALUE;
            break;
          case DecisionStrategyProto::SELECT_MAX_VALUE:
            selection = DecisionStrategyProto::SELECT_MIN_VALUE;
            break;
          case DecisionStrategyProto::SELECT_LOWER_HALF:
            selection = DecisionStrategyProto::SELECT_UPPER_HALF;
            break;
          case DecisionStrategyProto::SELECT_UPPER_HALF:
            selection = DecisionStrategyProto::SELECT_LOWER_HALF;
            break;
          default:
            break;
        }
      }

      const int var = PositiveRef(candidate_ref);
      const int64_t lb = view.Min(var);
      const int64_t ub = view.Max(var);
      switch (selection) {
        case DecisionStrategyProto::SELECT_MIN_VALUE:
          return view.LowerOrEqual(var, lb);
        case DecisionStrategyProto::SELECT_MAX_VALUE:
          return view.GreaterOrEqual(var, ub);
        case DecisionStrategyProto::SELECT_LOWER_HALF:
          return view.LowerOrEqual(var, lb + (ub - lb) / 2);
        case DecisionStrategyProto::SELECT_UPPER_HALF:
          return view.GreaterOrEqual(var, ub - (ub - lb) / 2);
        case DecisionStrategyProto::SELECT_MEDIAN_VALUE:
          return view.MedianValue(var);
        case DecisionStrategyProto::SELECT_RANDOM_HALF:
          return view.RandomSplit(var, lb, ub);
        default:
          LOG(FATAL) << "Unknown DomainReductionStrategy "
                     << strategy.domain_reduction_strategy();
      }
    }
    return BooleanOrIntegerLiteral();
  };
}

// TODO(user): Implement a routing search strategy.
std::function<BooleanOrIntegerLiteral()> ConstructHeuristicSearchStrategy(
    const CpModelProto& cp_model_proto, Model* model) {
  std::vector<std::function<BooleanOrIntegerLiteral()>> heuristics;
  if (ModelHasSchedulingConstraints(cp_model_proto)) {
    const auto& params = *model->GetOrCreate<SatParameters>();
    bool possible_new_constraints = false;
    if (params.use_dynamic_precedence_in_disjunctive()) {
      possible_new_constraints = true;
      heuristics.push_back(DisjunctivePrecedenceSearchHeuristic(model));
    }
    if (params.use_dynamic_precedence_in_cumulative()) {
      possible_new_constraints = true;
      heuristics.push_back(CumulativePrecedenceSearchHeuristic(model));
    }

    // Tricky: we need to create this at level zero in case there are no linear
    // constraints in the model at the beginning.
    //
    // TODO(user): Alternatively, support creation of SatPropagator at positive
    // level.
    if (possible_new_constraints && params.new_linear_propagation()) {
      model->GetOrCreate<LinearPropagator>();
    }

    heuristics.push_back(SchedulingSearchHeuristic(model));
  }
  if (ModelHasReservoirConstraints(cp_model_proto)) {
    heuristics.push_back(ReservoirSearchHeuristic(cp_model_proto, model));
  }
  if (heuristics.empty()) return nullptr;
  return SequentialSearch(std::move(heuristics));
}

std::function<BooleanOrIntegerLiteral()>
ConstructIntegerCompletionSearchStrategy(
    absl::Span<const IntegerVariable> variable_mapping,
    IntegerVariable objective_var, Model* model) {
  const auto& params = *model->GetOrCreate<SatParameters>();
  if (!params.instantiate_all_variables()) {
    return []() { return BooleanOrIntegerLiteral(); };
  }

  std::vector<IntegerVariable> decisions;
  for (const IntegerVariable var : variable_mapping) {
    if (var == kNoIntegerVariable) continue;

    // Make sure we try to fix the objective to its lowest value first.
    // TODO(user): we could also fix terms of the objective in the right
    // direction.
    if (var == NegationOf(objective_var)) {
      decisions.push_back(objective_var);
    } else {
      decisions.push_back(var);
    }
  }
  if (const auto* continuous = model->Get<ContinuousVariables>();
      continuous != nullptr && continuous->num_continuous > 0) {
    std::stable_partition(decisions.begin(), decisions.end(),
                          [continuous](IntegerVariable var) {
                            return !continuous->IsContinuous(var);
                          });
  }
  return FirstUnassignedVarAtItsMinHeuristic(decisions, model);
}

// Constructs a search strategy that follows the hint from the model.
std::function<BooleanOrIntegerLiteral()> ConstructHintSearchStrategy(
    const CpModelProto& cp_model_proto, CpModelMapping* mapping, Model* model) {
  std::vector<BooleanOrIntegerVariable> vars;
  std::vector<IntegerValue> values;
  for (int i = 0; i < cp_model_proto.solution_hint().vars_size(); ++i) {
    const int ref = cp_model_proto.solution_hint().vars(i);
    CHECK(RefIsPositive(ref));
    BooleanOrIntegerVariable var;
    if (mapping->IsBoolean(ref)) {
      var.bool_var = mapping->Literal(ref).Variable();
    } else {
      var.int_var = mapping->Integer(ref);
    }
    vars.push_back(var);
    values.push_back(IntegerValue(cp_model_proto.solution_hint().values(i)));
  }
  return FollowHint(vars, values, model);
}

void ConstructFixedSearchStrategy(SearchHeuristics* h, Model* model) {
  // We start with the user-specified heuristic.
  std::vector<std::function<BooleanOrIntegerLiteral()>> heuristics;
  if (h->user_search != nullptr) {
    heuristics.push_back(h->user_search);
  }
  if (h->heuristic_search != nullptr) {
    heuristics.push_back(h->heuristic_search);
  } else {
    heuristics.push_back(PseudoCost(model));
  }
  if (h->integer_completion_search != nullptr) {
    heuristics.push_back(h->integer_completion_search);
  }

  h->fixed_search = SequentialSearch(std::move(heuristics));
}

std::function<BooleanOrIntegerLiteral()> InstrumentSearchStrategy(
    const CpModelProto& cp_model_proto,
    absl::Span<const IntegerVariable> variable_mapping,
    const std::function<BooleanOrIntegerLiteral()>& instrumented_strategy,
    Model* model) {
  std::vector<int> ref_to_display;
  for (int i = 0; i < cp_model_proto.variables_size(); ++i) {
    if (variable_mapping[i] == kNoIntegerVariable) continue;
    if (cp_model_proto.variables(i).name().empty()) continue;
    ref_to_display.push_back(i);
  }
  std::sort(ref_to_display.begin(), ref_to_display.end(), [&](int i, int j) {
    return cp_model_proto.variables(i).name() <
           cp_model_proto.variables(j).name();
  });

  std::vector<std::pair<int64_t, int64_t>> old_domains(variable_mapping.size());
  return [instrumented_strategy, model, variable_mapping, &cp_model_proto,
          old_domains, ref_to_display]() mutable {
    const BooleanOrIntegerLiteral decision = instrumented_strategy();
    if (!decision.HasValue()) return decision;

    if (decision.boolean_literal_index != kNoLiteralIndex) {
      const Literal l = Literal(decision.boolean_literal_index);
      LOG(INFO) << "Boolean decision " << l;
      const auto& encoder = model->Get<IntegerEncoder>();
      for (const IntegerLiteral i_lit : encoder->GetIntegerLiterals(l)) {
        LOG(INFO) << " - associated with " << i_lit;
      }
      for (const auto [var, value] : encoder->GetEqualityLiterals(l)) {
        LOG(INFO) << " - associated with " << var << " == " << value;
      }
    } else {
      LOG(INFO) << "Integer decision " << decision.integer_literal;
    }
    const int level = model->Get<Trail>()->CurrentDecisionLevel();
    std::string to_display =
        absl::StrCat("Diff since last call, level=", level, "\n");
    IntegerTrail* integer_trail = model->GetOrCreate<IntegerTrail>();
    for (const int ref : ref_to_display) {
      const IntegerVariable var = variable_mapping[ref];
      const std::pair<int64_t, int64_t> new_domain(
          integer_trail->LowerBound(var).value(),
          integer_trail->UpperBound(var).value());
      if (new_domain != old_domains[ref]) {
        absl::StrAppend(&to_display, cp_model_proto.variables(ref).name(), " [",
                        old_domains[ref].first, ",", old_domains[ref].second,
                        "] -> [", new_domain.first, ",", new_domain.second,
                        "]\n");
        old_domains[ref] = new_domain;
      }
    }
    LOG(INFO) << to_display;
    return decision;
  };
}

absl::flat_hash_map<std::string, SatParameters> GetNamedParameters(
    SatParameters base_params) {
  absl::flat_hash_map<std::string, SatParameters> strategies;

  // By default we disable logging when we generate a set of parameters. It
  // is possible to force it by setting it in the corresponding named parameter
  // via the subsolver_params field.
  base_params.set_log_search_progress(false);

  // The "default" name can be used for the base_params unchanged.
  strategies["default"] = base_params;

  // Lp variations only.
  {
    SatParameters new_params = base_params;
    new_params.set_linearization_level(0);
    strategies["no_lp"] = new_params;
    new_params.set_linearization_level(1);
    strategies["default_lp"] = new_params;
    new_params.set_linearization_level(2);
    new_params.set_add_lp_constraints_lazily(false);
    strategies["max_lp"] = new_params;
    new_params.set_use_symmetry_in_lp(true);
    strategies["max_lp_sym"] = new_params;
  }

  // Root-node primal simplex LP worker (no cuts).
  {
    SatParameters new_params = base_params;
    new_params.set_is_primal_lp_worker(true);
    new_params.set_linearization_level(2);
    new_params.set_add_lp_constraints_lazily(false);
    new_params.set_cut_level(0);
    new_params.set_max_cut_rounds_at_level_zero(0);
    new_params.set_root_lp_iterations(100'000);
    // Cap deterministic time so primal_root_lp frees the thread if neither
    // primal nor dual can solve a very hard or degenerate root LP.
    new_params.set_max_deterministic_time(
        std::min(base_params.max_deterministic_time(), 60.0));
    strategies["primal_root_lp"] = new_params;
  }

  // Core. Note that we disable the lp here because it is faster on the minizinc
  // benchmark.
  //
  // TODO(user): Do more experiments, the LP with core could be useful, but we
  // probably need to incorporate the newly created integer variables from the
  // core algorithm into the LP.
  {
    SatParameters new_params = base_params;
    new_params.set_search_branching(SatParameters::AUTOMATIC_SEARCH);
    new_params.set_optimize_with_core(true);
    new_params.set_linearization_level(0);
    strategies["core"] = new_params;
  }

  // It can be interesting to try core and lp.
  {
    SatParameters new_params = base_params;
    new_params.set_search_branching(SatParameters::AUTOMATIC_SEARCH);
    new_params.set_optimize_with_core(true);
    new_params.set_linearization_level(1);
    strategies["core_default_lp"] = new_params;
  }

  {
    SatParameters new_params = base_params;
    new_params.set_search_branching(SatParameters::AUTOMATIC_SEARCH);
    new_params.set_optimize_with_core(true);
    new_params.set_linearization_level(2);
    strategies["core_max_lp"] = new_params;
  }

  {
    SatParameters new_params = base_params;
    new_params.set_search_branching(SatParameters::AUTOMATIC_SEARCH);
    new_params.set_optimize_with_core(true);
    new_params.set_optimize_with_max_hs(true);
    new_params.set_initial_polarity(SatParameters::POLARITY_RANDOM);
    new_params.set_preferred_variable_order(SatParameters::IN_RANDOM_ORDER);
    new_params.set_random_polarity_ratio(0.3);
    new_params.set_random_branches_ratio(0.3);

    new_params.set_linearization_level(0);
    strategies["max_hs_no_lp"] = new_params;
    new_params.set_linearization_level(2);
    strategies["max_hs_max_lp"] = new_params;
  }

  {
    SatParameters new_params = base_params;
    new_params.set_optimize_with_lb_tree_search(true);
    // We do not want to change the objective_var lb from outside as it gives
    // better results to only use locally derived reasons in that algo.
    new_params.set_share_objective_bounds(false);

    new_params.set_linearization_level(0);
    strategies["lb_tree_search_no_lp"] = new_params;

    new_params.set_linearization_level(2);
    if (base_params.use_dual_scheduling_heuristics()) {
      AddExtraSchedulingPropagators(new_params);
    }
    // We want to spend more time on the LP here.
    new_params.set_add_lp_constraints_lazily(false);
    new_params.set_root_lp_iterations(100'000);
    strategies["lb_tree_search"] = new_params;
  }

  {
    SatParameters new_params = base_params;
    new_params.set_use_objective_lb_search(true);

    new_params.set_linearization_level(0);
    strategies["objective_lb_search_no_lp"] = new_params;

    new_params.set_linearization_level(1);
    strategies["objective_lb_search"] = new_params;

    if (base_params.use_dual_scheduling_heuristics()) {
      AddLightSchedulingPropagators(new_params);
    }
    new_params.set_linearization_level(2);
    strategies["objective_lb_search_max_lp"] = new_params;
  }

  {
    SatParameters new_params = base_params;
    new_params.set_use_objective_shaving_search(true);
    new_params.set_cp_model_presolve(true);
    new_params.set_cp_model_probing_level(0);
    new_params.set_symmetry_level(0);
    new_params.set_use_dynamic_precedence_in_disjunctive(true);
    strategies["objective_shaving"] = new_params;

    new_params.set_linearization_level(0);
    strategies["objective_shaving_no_lp"] = new_params;

    // TODO(user): These are really slow, we should probably tune them.
    // For now we only add them where we already have a slow LP.
    // Note that this is the same logic for "objective_lb_search" above.
    // Note: using light scheduling here has a negative impact on some of the
    // scheduling problems (proving time for mmlib50_5010_1.mm).
    if (base_params.use_dual_scheduling_heuristics()) {
      AddExtraSchedulingPropagators(new_params);
    }
    new_params.set_linearization_level(2);
    strategies["objective_shaving_max_lp"] = new_params;
  }

  {
    SatParameters new_params = base_params;
    new_params.set_search_branching(SatParameters::AUTOMATIC_SEARCH);
    new_params.set_use_probing_search(true);
    new_params.set_at_most_one_max_expansion_size(2);
    if (base_params.use_dual_scheduling_heuristics()) {
      AddLightSchedulingPropagators(new_params);
    }
    new_params.set_cut_level(0);
    strategies["probing"] = new_params;

    new_params.set_linearization_level(0);
    strategies["probing_no_lp"] = new_params;

    // We want to spend more time on the LP here.
    new_params.set_linearization_level(2);
    new_params.set_cut_level(1);
    new_params.set_add_lp_constraints_lazily(false);
    new_params.set_root_lp_iterations(100'000);
    strategies["probing_max_lp"] = new_params;
  }

  {
    SatParameters new_params = base_params;
    new_params.set_search_branching(SatParameters::ROUND_ROBIN_SHAVING_SEARCH);
    new_params.set_cut_level(0);
    new_params.set_shaving_search_deterministic_time(0.0);
    strategies["shaving"] = new_params;

    new_params.set_linearization_level(0);
    strategies["shaving_no_lp"] = new_params;

    // We want to spend more time on the LP here.
    new_params.set_linearization_level(2);
    new_params.set_cut_level(1);
    new_params.set_add_lp_constraints_lazily(false);
    new_params.set_root_lp_iterations(100'000);
    strategies["shaving_max_lp"] = new_params;
  }

  {
    SatParameters new_params = base_params;
    new_params.set_search_branching(SatParameters::ROUND_ROBIN_SHAVING_SEARCH);
    new_params.set_cut_level(0);
    new_params.set_shaving_search_restart_limit(0);
    strategies["shaving_dt"] = new_params;

    new_params.set_linearization_level(0);
    strategies["shaving_dt_no_lp"] = new_params;

    // We want to spend more time on the LP here.
    new_params.set_linearization_level(2);
    new_params.set_cut_level(1);
    new_params.set_add_lp_constraints_lazily(false);
    new_params.set_root_lp_iterations(100'000);
    strategies["shaving_dt_max_lp"] = new_params;
  }

  // Search variation.
  {
    SatParameters new_params = base_params;
    new_params.set_search_branching(SatParameters::AUTOMATIC_SEARCH);
    strategies["auto"] = new_params;

    new_params.set_search_branching(SatParameters::FIXED_SEARCH);
    new_params.set_use_dynamic_precedence_in_disjunctive(false);
    new_params.set_use_dynamic_precedence_in_cumulative(false);
    strategies["fixed"] = new_params;

    new_params.set_linearization_level(0);
    strategies["fixed_no_lp"] = new_params;

    new_params.set_linearization_level(2);
    new_params.set_add_lp_constraints_lazily(false);
    new_params.set_root_lp_iterations(100'000);
    strategies["fixed_max_lp"] = new_params;
  }

  // Alternating automatic and less strict fixed search.
  {
    SatParameters new_params = base_params;
    new_params.set_search_branching(SatParameters::ALT_FIXED_SEARCH);
    strategies["alt_fixed"] = new_params;

    new_params.set_linearization_level(0);
    strategies["alt_fixed_no_lp"] = new_params;

    new_params.set_linearization_level(2);
    new_params.set_add_lp_constraints_lazily(false);
    new_params.set_root_lp_iterations(100'000);
    strategies["alt_fixed_max_lp"] = new_params;
  }

  // Portfolio search.
  {
    SatParameters new_params = base_params;
    new_params.set_search_branching(SatParameters::PORTFOLIO_SEARCH);
    strategies["portfolio"] = new_params;

    new_params.set_linearization_level(0);
    strategies["portfolio_no_lp"] = new_params;

    new_params.set_linearization_level(2);
    new_params.set_add_lp_constraints_lazily(false);
    new_params.set_root_lp_iterations(100'000);
    strategies["portfolio_max_lp"] = new_params;
  }

  // Quick restart.
  {
    // TODO(user): Experiment with search_random_variable_pool_size.
    SatParameters new_params = base_params;
    new_params.set_linearization_level(1);
    new_params.set_search_branching(
        SatParameters::PORTFOLIO_WITH_QUICK_RESTART_SEARCH);
    strategies["quick_restart"] = new_params;

    new_params.set_linearization_level(0);
    strategies["quick_restart_no_lp"] = new_params;

    new_params.set_linearization_level(2);
    strategies["quick_restart_max_lp"] = new_params;
  }

  {
    SatParameters new_params = base_params;
    new_params.set_linearization_level(2);
    new_params.set_search_branching(SatParameters::LP_SEARCH);
    if (base_params.use_dual_scheduling_heuristics()) {
      AddExtraSchedulingPropagators(new_params);
    }
    strategies["reduced_costs"] = new_params;
  }

  {
    // Note: no dual scheduling heuristics.
    SatParameters new_params = base_params;
    new_params.set_linearization_level(2);
    new_params.set_search_branching(SatParameters::PSEUDO_COST_SEARCH);
    new_params.set_exploit_best_solution(true);
    strategies["pseudo_costs"] = new_params;
  }

  // Less encoding.
  {
    SatParameters new_params = base_params;
    new_params.set_boolean_encoding_level(0);
    strategies["less_encoding"] = new_params;
  }

  // Base parameters for shared tree worker.
  {
    SatParameters new_params = base_params;
    new_params.set_use_shared_tree_search(true);
    new_params.set_search_branching(SatParameters::AUTOMATIC_SEARCH);

    // SharedTreeWorkers use assumptions, which artificially reduces the LBD
    // of learned clauses, reduce the cleanup LBD threshold to compensate, but
    // enable protection so we still keep good clauses for a while.
    new_params.set_clause_cleanup_lbd_bound(2);
    new_params.set_clause_cleanup_lbd_tier1(3);
    new_params.set_clause_cleanup_lbd_tier2(4);
    // Shared tree workers aim to keep specialized clause databases, clean up
    // more aggressively.
    new_params.set_clause_cleanup_period(base_params.clause_cleanup_period() /
                                         2);

    // These settings don't make sense with shared tree search, turn them off as
    // they can break things.
    new_params.set_optimize_with_core(false);
    new_params.set_optimize_with_lb_tree_search(false);
    new_params.set_optimize_with_max_hs(false);

    // Given that each worker works on a different part of the subtree, it might
    // not be a good idea to try to work on a global shared solution.
    //
    // TODO(user): Experiment more here, in particular we could follow it if
    // it falls into the current subtree.
    new_params.set_polarity_exploit_ls_hints(false);

    strategies["shared_tree"] = new_params;
  }

  // Base parameters for LNS worker.
  {
    SatParameters lns_params = base_params;
    lns_params.set_stop_after_first_solution(false);
    lns_params.set_cp_model_presolve(true);

    // We disable costly presolve/inprocessing.
    lns_params.set_use_sat_inprocessing(false);
    lns_params.set_cp_model_probing_level(0);
    lns_params.set_symmetry_level(0);
    lns_params.set_find_big_linear_overlap(false);
    lns_params.set_find_clauses_that_are_exactly_one(false);

    lns_params.set_log_search_progress(false);
    lns_params.set_debug_crash_on_bad_hint(false);  // Can happen in lns.
    lns_params.set_solution_pool_size(1);     // Keep the best solution found.
    lns_params.set_alternative_pool_size(0);  // Disable.
    strategies["lns"] = lns_params;

    // Note that we only do this for the derived parameters. The strategy "lns"
    // will be handled along with the other ones.
    auto it = absl::c_find_if(
        base_params.subsolver_params(),
        [](const SatParameters& params) { return params.name() == "lns"; });
    if (it != base_params.subsolver_params().end()) {
      lns_params.MergeFrom(*it);
    }

    SatParameters lns_params_base = lns_params;
    lns_params_base.set_linearization_level(0);
    lns_params_base.set_search_branching(SatParameters::AUTOMATIC_SEARCH);
    strategies["lns_base"] = lns_params_base;

    SatParameters lns_params_stalling = lns_params;
    lns_params_stalling.set_search_branching(SatParameters::PORTFOLIO_SEARCH);
    lns_params_stalling.set_search_random_variable_pool_size(5);
    strategies["lns_stalling"] = lns_params_stalling;

    // For routing, the LP relaxation seems pretty important, so we prefer a
    // high linearization level to solve LNS subproblems.
    SatParameters lns_params_routing = lns_params;
    lns_params_routing.set_linearization_level(2);
    lns_params_routing.set_search_branching(SatParameters::AUTOMATIC_SEARCH);
    strategies["lns_routing"] = lns_params_routing;
  }

  // Add user-defined ones.
  // Note that this might be merged to our default ones.
  for (const SatParameters& params : base_params.subsolver_params()) {
    auto it = strategies.find(params.name());
    if (it != strategies.end()) {
      it->second.MergeFrom(params);
    } else {
      // Merge the named parameters with the base parameters to create the new
      // parameters.
      SatParameters new_params = base_params;
      new_params.MergeFrom(params);
      strategies[params.name()] = new_params;
    }
  }

  // Fix names (we don't set them above).
  for (auto& [name, params] : strategies) {
    params.set_name(name);
  }

  return strategies;
}

// Note: in flatzinc setting, we know we always have a fixed search defined.
//
// Things to try:
//   - Specialize for purely boolean problems
//   - Disable linearization_level options for non linear problems
//   - Fast restart in randomized search
//   - Different propagation levels for scheduling constraints
std::vector<SatParameters> GetFullWorkerParameters(
    const CpModelProto& cp_model, SolverLogger* logger,
    SatParameters* base_params, SubsolverNameFilter* name_filter) {
  // Defines a set of named strategies so it is easier to read in one place
  // the ones that are used. See below.
  const auto strategies = GetNamedParameters(*base_params);

  // We only use a "fixed search" worker if some strategy is specified or
  // if we have a scheduling model.
  //
  // TODO(user): For scheduling, this is important to find a good first solution
  // but afterwards it is not really great and should probably be replaced by a
  // LNS worker.
  const bool use_fixed_strategy = !cp_model.search_strategy().empty() ||
                                  ModelHasSchedulingConstraints(cp_model);

  // Our current set of strategies
  std::vector<std::string> names;

  // Starts by adding user-specified ones.
  for (const std::string& name : base_params->extra_subsolvers()) {
    names.push_back(name);
  }

  // We use the default if empty.
  if (base_params->subsolvers().empty()) {
    // Note that the order is important as the list can be truncated.
    names.push_back("default_lp");
    names.push_back("fixed");
    names.push_back("core");
    names.push_back("no_lp");
    if (cp_model.has_symmetry()) {
      names.push_back("max_lp_sym");
    } else {
      names.push_back("max_lp");
    }
    names.push_back("quick_restart_no_lp");
    names.push_back("reduced_costs");
    names.push_back("shaving_no_lp");
    names.push_back("pseudo_costs");
    names.push_back("lb_tree_search");
    names.push_back("probing_no_lp");
    names.push_back("objective_lb_search");
    names.push_back("objective_shaving_no_lp");
    names.push_back("quick_restart");
    names.push_back("objective_shaving_max_lp");
    names.push_back("shaving_max_lp");
    names.push_back("probing_max_lp");
    names.push_back("objective_lb_search_no_lp");
    names.push_back("objective_lb_search_max_lp");
    if (cp_model.has_symmetry()) {
      names.push_back("max_lp");
    }
  } else {
    for (const std::string& name : base_params->subsolvers()) {
      // Hack for flatzinc. At the time of parameter setting, the objective is
      // not expanded. So we do not know if core is applicable or not.
      const std::string prefix = "core_or_";
      if (absl::StartsWith(name, prefix)) {
        if (!cp_model.has_objective() ||
            cp_model.objective().vars_size() <= 1) {
          names.push_back(name.substr(prefix.size()));
        } else {
          names.push_back("core");
        }
      } else {
        names.push_back(name);
      }
    }
  }

  // Remove the names that should be ignored.
  int new_size = 0;
  for (const std::string& name : names) {
    if (name_filter->Keep(name)) {
      names[new_size++] = name;
    }
  }
  names.resize(new_size);

  // Creates the diverse set of parameters with names and seed.
  std::vector<SatParameters> result;
  for (const std::string& name : names) {
    SatParameters params = strategies.at(name);

    // Do some filtering.
    if (!use_fixed_strategy &&
        params.search_branching() == SatParameters::FIXED_SEARCH) {
      continue;
    }
    // As of November 2025, we don't support any LP reasoning when producing an
    // UNSAT proof.
    if ((params.check_lrat_proof() || params.output_lrat_proof()) &&
        params.linearization_level() > 1) {
      continue;
    }

    // In the corner case of empty variables, let's not schedule the probing as
    // it currently just loops forever instead of returning right away.
    if (params.use_probing_search() && cp_model.variables().empty()) continue;

    if (cp_model.has_objective() && !cp_model.objective().vars().empty()) {
      // Disable core search if there is only 1 term in the objective.
      if (cp_model.objective().vars().size() == 1 &&
          params.optimize_with_core()) {
        continue;
      }

      if (name == "less_encoding") continue;
    } else {
      // Remove subsolvers that require an objective.
      if (params.optimize_with_lb_tree_search()) continue;
      if (params.optimize_with_core()) continue;
      if (params.use_objective_lb_search()) continue;
      if (params.use_objective_shaving_search()) continue;
      if (params.search_branching() == SatParameters::LP_SEARCH) continue;
      if (params.search_branching() == SatParameters::PSEUDO_COST_SEARCH) {
        continue;
      }
    }

    // Add this strategy.
    params.set_name(name);
    params.set_random_seed(CombineSeed(
        base_params->random_seed(), static_cast<int64_t>(result.size()) + 1));
    result.push_back(params);
  }

  // In interleaved mode, we run all of them.
  //
  // TODO(user): Actually make sure the gap num_workers <-> num_heuristics is
  // contained.
  if (base_params->interleave_search()) return result;

  // Apply the logic for how many we keep.
  // Compute the number of shared tree workers.
  int num_shared_tree_workers = base_params->shared_tree_num_workers();
  const int num_workers = base_params->num_workers();
  const bool has_objective =
      cp_model.has_objective() && !cp_model.objective().vars().empty();
  if (cp_model.assumptions().empty()) {
    // Set the number of shared tree workers if it was not set.
    // Note: it has to be done after presolve, as presolve might empty
    // the objective.
    if (num_shared_tree_workers == -1) {
      if (has_objective) {
        // We reserve 24 workers for the main solver (full solvers and
        // first_solution solvers or interleaved solvers), and then we split the
        // rest between the main solver and the shared tree search.
        num_shared_tree_workers = std::max((num_workers - 24) / 2, 0);
      } else {
        // We target 4 shared tree workers with 16 workers, and a growth rate
        // after 16 workers of 3/4.
        num_shared_tree_workers = std::max((num_workers - 8) / 2, 0) +
                                  std::max((num_workers - 16) / 4, 0);
      }
      // We need at least 4 workers for the shared tree search to be efficient.
      if (num_shared_tree_workers >= 4) {
        base_params->set_shared_tree_num_workers(num_shared_tree_workers);
        SOLVER_LOG(logger, "Setting number of shared tree workers to ",
                   num_shared_tree_workers);
      } else {
        base_params->set_shared_tree_num_workers(0);
        SOLVER_LOG(logger, "Not using shared tree search");
      }
    } else if (num_shared_tree_workers == 0) {
      SOLVER_LOG(logger, "Shared tree search is disabled");
    } else {
      SOLVER_LOG(logger, "Using ", num_shared_tree_workers,
                 " shared tree workers");
    }
  } else if (base_params->shared_tree_num_workers() > 0) {
    base_params->set_shared_tree_num_workers(0);
    SOLVER_LOG(logger,
               "Not using shared tree search as the model has assumptions");
  }

  DCHECK_GE(num_shared_tree_workers, 0);
  int target_subsolver_size = base_params->num_full_subsolvers();
  const bool force_num_full_subsolvers = target_subsolver_size > 0;
  if (target_subsolver_size == 0) {
    // Derive some automatic number to leave room for LS/LNS and other
    // strategies not taken into account here.
    const auto heuristic_num_workers = [has_objective](int num_workers) {
      DCHECK_GE(num_workers, 0);
      if (has_objective) {
        if (num_workers == 1) return 1;
        if (num_workers <= 4) return num_workers - 1;
        if (num_workers <= 8) return num_workers - 2;
        if (num_workers <= 16) return num_workers - (num_workers / 4 + 1);
        return num_workers - (num_workers / 2) + 4;
      } else {
        if (num_workers == 1) return 1;
        if (num_workers <= 4) return num_workers - 1;
        if (num_workers <= 8) return num_workers - 2;
        if (num_workers <= 16) return num_workers - (num_workers / 4);
        return num_workers - (num_workers / 4);
      }
    };
    target_subsolver_size =
        std::max(0, heuristic_num_workers(base_params->num_workers()) -
                        num_shared_tree_workers);
  } else {
    // We cap the number of subsolvers by the number of workers.
    target_subsolver_size =
        std::min(target_subsolver_size, base_params->num_workers());
  }

  if (result.size() > target_subsolver_size) {
    result.resize(std::max(0, target_subsolver_size));
  } else if (!result.empty() && force_num_full_subsolvers) {
    // If we have fewer parameters, duplicate the first one until we have
    // enough. This is a bit hacky but easily allows doing experiments with n
    // times the same subsolver.
    while (result.size() < target_subsolver_size) {
      result.push_back(result[0]);
    }
  }

  // Add shared tree workers if asked.
  for (int i = 0; i < num_shared_tree_workers; ++i) {
    SatParameters params = strategies.at("shared_tree");
    if (!has_objective && i % 2 == 0) {
      params.set_linearization_level(0);
    }
    params.set_random_seed(CombineSeed(
        base_params->random_seed(), static_cast<int64_t>(result.size()) + 1));
    result.push_back(params);
  }

  return result;
}

std::vector<SatParameters> GetFirstSolutionBaseParams(
    const CpModelProto& cp_model, const SatParameters& base_params) {
  std::vector<SatParameters> result;

  const auto get_base = [&result, &base_params]() {
    SatParameters new_params = base_params;
    new_params.set_log_search_progress(false);

    const int base_seed = base_params.random_seed();
    new_params.set_random_seed(CombineSeed(base_seed, result.size()));
    return new_params;
  };

  if (ModelHasReservoirConstraints(cp_model)) {
    SatParameters new_params = get_base();
    new_params.set_name("fs_reservoir_no_lp");
    new_params.set_linearization_level(0);
    new_params.set_search_branching(SatParameters::FIXED_SEARCH);
    new_params.set_search_random_variable_pool_size(5);
    new_params.set_use_phase_saving(false);
    result.push_back(new_params);
  }

  // Random search.
  for (int i = 0; i < 2; ++i) {
    SatParameters new_params = get_base();
    new_params.set_search_random_variable_pool_size(5);
    new_params.set_search_branching(SatParameters::RANDOMIZED_SEARCH);
    if (i % 2 == 0) {
      new_params.set_name("fs_random_no_lp");
      new_params.set_linearization_level(0);
      new_params.set_polarity_exploit_ls_hints(true);
    } else {
      new_params.set_name("fs_random");
    }
    result.push_back(new_params);
  }

  // Random quick restart.
  for (int i = 0; i < 2; ++i) {
    SatParameters new_params = get_base();
    new_params.set_search_random_variable_pool_size(5);
    new_params.set_search_branching(
        SatParameters::PORTFOLIO_WITH_QUICK_RESTART_SEARCH);
    if (i % 2 == 0) {
      new_params.set_name("fs_random_quick_restart_no_lp");
      new_params.set_linearization_level(0);
    } else {
      new_params.set_name("fs_random_quick_restart");
    }
    result.push_back(new_params);
  }

  return result;
}

std::vector<SatParameters> RepeatParameters(
    absl::Span<const SatParameters> base_params, int num_params_to_generate) {
  // Return if we are done.
  std::vector<SatParameters> result;
  result.assign(base_params.begin(), base_params.end());
  if (result.empty()) return result;
  if (result.size() >= num_params_to_generate) {
    result.resize(num_params_to_generate);
    return result;
  }

  // Repeat parameters until we have enough.
  int i = 0;
  const int base_size = result.size();
  while (result.size() < num_params_to_generate) {
    result.push_back(result[i % base_size]);
    result.back().set_random_seed(CombineSeed(result.back().random_seed(), i));
    ++i;
  }
  return result;
}

SubsolverNameFilter::SubsolverNameFilter(const SatParameters& params) {
  for (const auto& pattern : params.filter_subsolvers()) {
    filter_patterns_.push_back(pattern);
  }
  for (const auto& pattern : params.ignore_subsolvers()) {
    ignore_patterns_.push_back(pattern);
  }

  // Hack for backward compatibility and ease of use.
  if (params.use_ls_only()) {
    filter_patterns_.push_back("ls*");
  }

  if (params.use_lns_only()) {
    // Still add first solution solvers.
    filter_patterns_.push_back("ls");
    filter_patterns_.push_back("ls_lin");
    filter_patterns_.push_back("fs*");
    filter_patterns_.push_back("lns*");
  }
}

bool SubsolverNameFilter::Keep(absl::string_view name) {
  last_name_ = name;
  if (!filter_patterns_.empty()) {
    bool keep = false;
    for (const absl::string_view pattern : filter_patterns_) {
      if (FNMatch(pattern, name)) {
        keep = true;
        break;
      }
    }
    if (!keep) {
      ignored_.emplace_back(name);
      return false;
    }
  }
  for (const absl::string_view pattern : ignore_patterns_) {
    if (FNMatch(pattern, name)) {
      ignored_.emplace_back(name);
      return false;
    }
  }
  return true;
}

bool SubsolverNameFilter::FNMatch(absl::string_view pattern,
                                  absl::string_view str) {
  // Glob matching ('*' and '?') with backtracking to the last '*'.
  size_t pattern_index = 0;
  size_t str_index = 0;
  size_t last_star_index = absl::string_view::npos;
  size_t star_match_index = 0;
  while (str_index < str.size()) {
    if (pattern_index < pattern.size() && pattern[pattern_index] == '*') {
      last_star_index = pattern_index++;
      star_match_index = str_index;
    } else if (pattern_index < pattern.size() &&
               (pattern[pattern_index] == '?' ||
                pattern[pattern_index] == str[str_index])) {
      ++pattern_index;
      ++str_index;
    } else if (last_star_index != absl::string_view::npos) {
      pattern_index = last_star_index + 1;
      str_index = ++star_match_index;
    } else {
      return false;
    }
  }
  while (pattern_index < pattern.size() && pattern[pattern_index] == '*') {
    ++pattern_index;
  }
  return pattern_index == pattern.size();
}

}  // namespace sat
}  // namespace operations_research
