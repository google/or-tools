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

#include "ortools/sat/timetable.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "absl/log/check.h"
#include "absl/types/span.h"
#include "ortools/sat/enforcement.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_trail.h"
#include "ortools/sat/scheduling_helpers.h"
#include "ortools/sat/synchronization.h"
#include "ortools/sat/util.h"
#include "ortools/util/deterministic_time.h"
#include "ortools/util/sort.h"
#include "ortools/util/strong_integers.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

void AddReservoirConstraint(absl::Span<const Literal> enforcement_literals,
                            absl::Span<const AffineExpression> times,
                            absl::Span<const AffineExpression> deltas,
                            absl::Span<const Literal> presences,
                            int64_t min_level, int64_t max_level,
                            Model* model) {
  // We only create a side if it can fail.
  IntegerValue min_possible(0);
  IntegerValue max_possible(0);
  auto* integer_trail = model->GetOrCreate<IntegerTrail>();
  for (const AffineExpression d : deltas) {
    min_possible += std::min(IntegerValue(0), integer_trail->LowerBound(d));
    max_possible += std::max(IntegerValue(0), integer_trail->UpperBound(d));
  }
  if (max_possible > max_level) {
    model->TakeOwnership(
        new ReservoirTimeTabling(enforcement_literals, times, deltas, presences,
                                 IntegerValue(max_level), model));
  }
  if (min_possible < min_level) {
    std::vector<AffineExpression> negated_deltas;
    for (const AffineExpression& ref : deltas) {
      negated_deltas.push_back(ref.Negated());
    }
    model->TakeOwnership(
        new ReservoirTimeTabling(enforcement_literals, times, negated_deltas,
                                 presences, IntegerValue(-min_level), model));
  }
}

namespace {

// Sentinel strictly greater than every valid IntegerVariable bound (fits in
// int64_t because kMaxIntegerValue == INT64_MAX - 1). Used both for inactive
// events in `sorted_events_` and for the trailing sentinel in `profile_`.
constexpr IntegerValue kInactiveEventTime = kMaxIntegerValue + 1;

}  // namespace

ReservoirTimeTabling::~ReservoirTimeTabling() {
  if (shared_stats_ == nullptr) return;
  std::vector<std::pair<std::string, int64_t>> stats;
  stats.push_back({"ReservoirTimeTabling/num_calls", num_calls_});
  stats.push_back({"ReservoirTimeTabling/num_conflicts", num_conflicts_});
  stats.push_back({"ReservoirTimeTabling/num_explanations", num_explanations_});
  stats.push_back({"ReservoirTimeTabling/num_cached_explanations",
                   num_cached_explanations_});
  stats.push_back({"ReservoirTimeTabling/num_lb_push", num_time_increases_});
  stats.push_back({"ReservoirTimeTabling/num_ub_push", num_time_decreases_});
  stats.push_back(
      {"ReservoirTimeTabling/num_delta_ub_push", num_delta_decreases_});
  stats.push_back(
      {"ReservoirTimeTabling/num_presence_push", num_presence_pushes_});
  shared_stats_->AddStats(stats);
}

ReservoirTimeTabling::ReservoirTimeTabling(
    absl::Span<const Literal> enforcement_literals,
    absl::Span<const AffineExpression> times,
    absl::Span<const AffineExpression> deltas,
    absl::Span<const Literal> presences, IntegerValue capacity, Model* model)
    : enforcement_literals_(enforcement_literals.begin(),
                            enforcement_literals.end()),
      times_(times.begin(), times.end()),
      deltas_(deltas.begin(), deltas.end()),
      presences_(presences.begin(), presences.end()),
      capacity_(capacity),
      trail_(*model->GetOrCreate<Trail>()),
      assignment_(trail_.Assignment()),
      integer_trail_(*model->GetOrCreate<IntegerTrail>()),
      rev_int_repository_(model->GetOrCreate<RevIntRepository>()),
      shared_stats_(model->GetOrCreate<SharedStatistics>()),
      enforcement_helper_(*model->GetOrCreate<EnforcementHelper>()) {
  auto* watcher = model->GetOrCreate<GenericLiteralWatcher>();
  const int id = watcher->Register(this);
  const int num_events = times.size();
  for (int e = 0; e < num_events; e++) {
    watcher->WatchLowerBound(deltas_[e], id);
    const bool variable_delta = !integer_trail_.IsFixed(deltas_[e]);
    if (integer_trail_.UpperBound(deltas_[e]) > 0 || variable_delta) {
      watcher->WatchUpperBound(times_[e], id);
      watcher->WatchLiteral(presences_[e], id);
    }
    if (integer_trail_.LowerBound(deltas_[e]) < 0) {
      watcher->WatchLowerBound(times_[e], id);
      watcher->WatchLiteral(presences_[e].Negated(), id);
    }
  }
  watcher->NotifyThatPropagatorMayNotReachFixedPointInOnePass(id);
  enforcement_id_ =
      enforcement_helper_.Register(enforcement_literals, watcher, id);

  // We know the maximum size of the profile (+2 for sentinels).
  sorted_events_.resize(num_events);
  for (int e = 0; e < num_events; ++e) {
    sorted_events_[e] = {kInactiveEventTime, IntegerValue(0), e};
  }
  event_to_profile_index_.assign(num_events, -1);
  profile_.ClearAndReserve(num_events + 2);
  suffix_max_index_.ClearAndReserve(num_events + 2);

  // Reserve temporary buffers used for eager conflict/presence explanations.
  literal_reason_.reserve(num_events);
  integer_reason_.reserve(2 * num_events);
}

bool ReservoirTimeTabling::Propagate() {
  const EnforcementStatus status = enforcement_helper_.Status(enforcement_id_);
  if (status == EnforcementStatus::IS_FALSE ||
      status == EnforcementStatus::CANNOT_PROPAGATE) {
    return true;
  }

  ++num_calls_;
  const int num_events = times_.size();
  if (!BuildProfile()) {
    ++num_conflicts_;
    return false;
  }
  if (status != EnforcementStatus::IS_ENFORCED) return true;

  const Literal* presences = presences_.data();
  const AffineExpression* deltas = deltas_.data();
  const IntegerValue max_h = max_profile_height_;
  for (int e = 0; e < num_events; e++) {
    if (assignment_.LiteralIsFalse(presences[e])) continue;

    // For positive delta_min, we can maybe increase the min time or force
    // absence.
    const IntegerValue min_d = integer_trail_.LowerBound(deltas[e]);
    if (min_d > 0 && max_h + min_d > capacity_ && !TryToIncreaseMin(e)) {
      ++num_conflicts_;
      return false;
    }

    // For negative delta_min, we can maybe decrease the max time or force
    // presence.
    if (min_d < 0 && max_h - min_d > capacity_ && !TryToDecreaseMax(e)) {
      ++num_conflicts_;
      return false;
    }

    // For present events with non-fixed demand, tighten the demand upper bound.
    if (assignment_.LiteralIsTrue(presences[e]) &&
        !integer_trail_.IsFixed(deltas[e]) &&
        max_h - min_d + integer_trail_.UpperBound(deltas[e]) > capacity_ &&
        !TryToDecreaseDeltaMax(e)) {
      ++num_conflicts_;
      return false;
    }
  }
  return true;
}

// We compute the lowest possible profile at time t.
//
// TODO(user): If we have precedences between events, we should be able to do
// more.
bool ReservoirTimeTabling::BuildProfile() {
  // Cache vector access and avoid checking bounds.
  const Literal* presences = presences_.data();
  const AffineExpression* deltas = deltas_.data();
  const AffineExpression* times = times_.data();

  // Update timestamps in-place and re-sort incrementally (O(N) when only a few
  // bounds changed since the last call).
  for (EventTimePoint& ev : sorted_events_) {
    const int e = ev.event;
    const IntegerValue min_d = integer_trail_.LowerBound(deltas[e]);
    if (min_d > 0) {
      // Only consider present events for positive deltas.
      if (assignment_.LiteralIsTrue(presences[e])) {
        ev.time = integer_trail_.UpperBound(times[e]);
        ev.delta = min_d;
      } else {
        ev.time = kInactiveEventTime;
        ev.delta = IntegerValue(0);
        event_to_profile_index_[e] = -1;
      }
    } else if (min_d < 0) {
      // Only consider non-absent events for negative deltas.
      if (!assignment_.LiteralIsFalse(presences[e])) {
        ev.time = integer_trail_.LowerBound(times[e]);
        ev.delta = min_d;
      } else {
        ev.time = kInactiveEventTime;
        ev.delta = IntegerValue(0);
        event_to_profile_index_[e] = -1;
      }
    } else {
      ev.time = kInactiveEventTime;
      ev.delta = IntegerValue(0);
      event_to_profile_index_[e] = -1;
    }
  }
  IncrementalSort(sorted_events_.begin(), sorted_events_.end());

  // Linearly collapse sorted events into profile_ and record each active
  // event's profile rectangle index for O(1) lookup during propagation.
  profile_.clear();
  profile_.push_back({kMinIntegerValue, IntegerValue(0)});  // Sentinel.
  int last = 0;
  for (const EventTimePoint& ev : sorted_events_) {
    if (ev.time == kInactiveEventTime) break;
    if (ev.time == profile_[last].start) {
      profile_[last].height += ev.delta;
    } else {
      ++last;
      profile_.push_back({ev.time, ev.delta + profile_[last - 1].height});
    }
    event_to_profile_index_[ev.event] = last;
  }
  profile_.push_back({kInactiveEventTime, profile_[last].height});  // Sentinel.

  // Conflict?
  const bool is_enforced = enforcement_helper_.Status(enforcement_id_) ==
                           EnforcementStatus::IS_ENFORCED;
  for (const ProfileRectangle& rect : profile_) {
    if (rect.height <= capacity_) continue;

    constexpr GlobalTrailIndex kCurrentTrail{std::numeric_limits<int>::max(),
                                             std::numeric_limits<int>::max(),
                                             std::numeric_limits<int>::max()};
    const IntegerValue slack = rect.height - (capacity_ + 1);
    FillReasonForProfileAtGivenTime(rect.start, /*event_to_ignore=*/-1, slack,
                                    kCurrentTrail, &literal_reason_,
                                    &integer_reason_);
    if (is_enforced) {
      return enforcement_helper_.ReportConflict(
          enforcement_id_, literal_reason_, integer_reason_);
    } else {
      return enforcement_helper_.PropagateWhenFalse(
          enforcement_id_, literal_reason_, integer_reason_);
    }
  }

  // Precompute suffix maximum indices over real rectangles [0, num_rects - 2].
  // Prefer later indices on ties so peak_time reasons are maximally relaxed.
  const int num_rects = profile_.size();
  DCHECK_GE(num_rects, 2);
  suffix_max_index_.resize(num_rects);
  suffix_max_index_[num_rects - 1] = num_rects - 2;
  suffix_max_index_[num_rects - 2] = num_rects - 2;
  for (int i = num_rects - 3; i >= 0; --i) {
    const int next_best = suffix_max_index_[i + 1];
    suffix_max_index_[i] =
        profile_[i].height > profile_[next_best].height ? i : next_best;
  }
  max_profile_height_ = profile_[suffix_max_index_[0]].height;

  return true;
}

namespace {

void AddLowerOrEqual(const AffineExpression& expr, IntegerValue bound,
                     std::vector<IntegerLiteral>* reason) {
  if (expr.IsConstant()) return;
  reason->push_back(expr.LowerOrEqual(bound));
}

void AddGreaterOrEqual(const AffineExpression& expr, IntegerValue bound,
                       std::vector<IntegerLiteral>* reason) {
  if (expr.IsConstant()) return;
  reason->push_back(expr.GreaterOrEqual(bound));
}

}  // namespace

void ReservoirTimeTabling::FillReasonForProfileAtGivenTime(
    IntegerValue t, int event_to_ignore, IntegerValue slack,
    GlobalTrailIndex source_index, std::vector<Literal>* literal_reason,
    std::vector<IntegerLiteral>* integer_reason) {
  ++num_explanations_;
  integer_reason->clear();
  literal_reason->clear();
  DCHECK_GE(slack, 0);

  const bool use_current_trail =
      source_index.integer_index == std::numeric_limits<int>::max();
  const auto lb_at = [&](const AffineExpression& expr) {
    if (use_current_trail) {
      return integer_trail_.LowerBound(expr);
    }
    return integer_trail_.LowerBoundBefore(expr, source_index);
  };
  const auto ub_at = [&](const AffineExpression& expr) {
    if (use_current_trail) {
      return integer_trail_.UpperBound(expr);
    }
    return integer_trail_.UpperBoundBefore(expr, source_index);
  };
  const auto is_true_at = [&](Literal lit) {
    if (!assignment_.LiteralIsTrue(lit)) return false;
    if (use_current_trail) return true;
    const AssignmentInfo& info = trail_.Info(lit.Variable());
    return info.level == 0 || info.trail_index < source_index.bool_index;
  };
  const auto is_false_at = [&](Literal lit) {
    if (!assignment_.LiteralIsFalse(lit)) return false;
    if (use_current_trail) return true;
    const AssignmentInfo& info = trail_.Info(lit.Variable());
    return info.level == 0 || info.trail_index < source_index.bool_index;
  };
  const auto is_true_at_level_zero = [&](Literal lit) {
    return assignment_.LiteralIsTrue(lit) &&
           trail_.Info(lit.Variable()).level == 0;
  };
  const auto is_false_at_level_zero = [&](Literal lit) {
    return assignment_.LiteralIsFalse(lit) &&
           trail_.Info(lit.Variable()).level == 0;
  };

  // Single-pass causal slack-minimized explanation using bound monotonicity
  // fast-paths to avoid trail history walks on unaffected events.
  const int num_events = times_.size();
  const AffineExpression* times = times_.data();
  const AffineExpression* deltas = deltas_.data();
  const Literal* presences = presences_.data();
  for (int e = 0; e < num_events; ++e) {
    if (e == event_to_ignore) continue;

    IntegerValue l0_min_d;
    IntegerValue min_d;
    if (deltas[e].IsConstant()) {
      l0_min_d = deltas[e].constant;
      min_d = l0_min_d;
    } else {
      l0_min_d = integer_trail_.LevelZeroLowerBound(deltas[e]);
      const IntegerValue cur_min_d = integer_trail_.LowerBound(deltas[e]);
      if (cur_min_d == l0_min_d || use_current_trail) {
        min_d = cur_min_d;
      } else {
        min_d = integer_trail_.LowerBoundBefore(deltas[e], source_index);
      }
    }

    if (min_d >= 0) {
      if (l0_min_d >= 0) {
        if (min_d == 0) continue;
        if (!assignment_.LiteralIsTrue(presences[e])) continue;
        // Monotonicity: ub at int_trail_index >= current ub.
        if (integer_trail_.UpperBound(times[e]) > t) continue;
        const bool time_free_at_l0 =
            integer_trail_.LevelZeroUpperBound(times[e]) <= t;
        const bool presence_free_at_l0 = is_true_at_level_zero(presences[e]);
        const bool delta_free_at_l0 = l0_min_d >= min_d;
        if (time_free_at_l0 && presence_free_at_l0 && delta_free_at_l0) {
          continue;
        }
        if (!presence_free_at_l0 && !is_true_at(presences[e])) continue;
        if (!time_free_at_l0 && ub_at(times[e]) > t) continue;

        if (min_d <= slack) {
          slack -= min_d;
          continue;
        }
        IntegerValue needed_d = min_d;
        if (slack > 0 && !delta_free_at_l0) {
          needed_d =
              std::max(IntegerValue(1), std::max(l0_min_d, min_d - slack));
          slack -= (min_d - needed_d);
        }
        if (needed_d > l0_min_d) {
          AddGreaterOrEqual(deltas[e], needed_d, integer_reason);
        }
        if (!time_free_at_l0) {
          AddLowerOrEqual(times[e], t, integer_reason);
        }
        if (!presence_free_at_l0) {
          literal_reason->push_back(presences[e].Negated());
        }
        continue;
      }

      // Zero-crossing variable demand (`l0_min_d < 0 <= min_d`).
      const bool participating =
          min_d > 0 && assignment_.LiteralIsTrue(presences[e]) &&
          integer_trail_.UpperBound(times[e]) <= t &&
          is_true_at(presences[e]) && ub_at(times[e]) <= t;
      if (participating) {
        const bool time_free_at_l0 =
            integer_trail_.LevelZeroUpperBound(times[e]) <= t;
        const bool presence_free_at_l0 = is_true_at_level_zero(presences[e]);
        if (min_d <= slack) {
          slack -= min_d;
          if (integer_trail_.LevelZeroLowerBound(times[e]) <= t) {
            AddGreaterOrEqual(deltas[e], 0, integer_reason);
          }
          continue;
        }
        IntegerValue needed_d = min_d;
        if (slack > 0) {
          needed_d = std::max(IntegerValue(1), min_d - slack);
          slack -= (min_d - needed_d);
        }
        AddGreaterOrEqual(deltas[e], needed_d, integer_reason);
        if (!time_free_at_l0) {
          AddLowerOrEqual(times[e], t, integer_reason);
        }
        if (!presence_free_at_l0) {
          literal_reason->push_back(presences[e].Negated());
        }
      } else {
        if (integer_trail_.LevelZeroLowerBound(times[e]) > t) continue;
        if (is_false_at(presences[e])) {
          if (!is_false_at_level_zero(presences[e])) {
            literal_reason->push_back(presences[e]);
          }
        } else {
          AddGreaterOrEqual(deltas[e], 0, integer_reason);
        }
      }
    } else {
      // Negative delta case (`min_d < 0`, so `l0_min_d <= min_d < 0`).
      DCHECK_LT(min_d, 0);
      if (integer_trail_.LevelZeroLowerBound(times[e]) > t) continue;
      // Monotonicity: if neither currently absent nor currently > t, then
      // guaranteed participating at `(bool_trail_index, int_trail_index)`.
      const bool cur_absent = assignment_.LiteralIsFalse(presences[e]);
      const bool cur_after_t = integer_trail_.LowerBound(times[e]) > t;
      if (!cur_absent && !cur_after_t) {
        if (l0_min_d >= min_d) continue;
        const IntegerValue needed_d = std::max(l0_min_d, min_d - slack);
        slack -= (min_d - needed_d);
        if (needed_d > l0_min_d) {
          AddGreaterOrEqual(deltas[e], needed_d, integer_reason);
        }
        continue;
      }
      if (cur_absent && is_false_at(presences[e])) {
        if (is_false_at_level_zero(presences[e])) continue;
        if (-l0_min_d <= slack) {
          slack += l0_min_d;
          continue;
        }
        literal_reason->push_back(presences[e]);
      } else if (cur_after_t && lb_at(times[e]) > t) {
        if (-l0_min_d <= slack) {
          slack += l0_min_d;
          continue;
        }
        AddGreaterOrEqual(times[e], t + 1, integer_reason);
      } else {
        if (l0_min_d >= min_d) continue;
        const IntegerValue needed_d = std::max(l0_min_d, min_d - slack);
        slack -= (min_d - needed_d);
        if (needed_d > l0_min_d) {
          AddGreaterOrEqual(deltas[e], needed_d, integer_reason);
        }
      }
    }
  }
}

bool ReservoirTimeTabling::EnqueueLazy(IntegerLiteral i_lit,
                                       LazyPushInfo info) {
  if (i_lit.bound <= integer_trail_.LowerBound(i_lit.var)) return true;
  if (trail_.CurrentDecisionLevel() == 0) {
    return integer_trail_.Enqueue(i_lit, {}, {});
  }
  info.decision_level = trail_.CurrentDecisionLevel();
  info.bool_trail_index = trail_.Index();
  rev_int_repository_->SaveState(&num_lazy_pushes_);
  if (num_lazy_pushes_ == 0 &&
      (!cached_reason_lits_.empty() || !cached_reason_ints_.empty())) {
    cached_reason_lits_.clear();
    cached_reason_ints_.clear();
  }
  if (num_lazy_pushes_ < static_cast<int>(lazy_push_infos_.size())) {
    lazy_push_infos_.resize(num_lazy_pushes_);
  }
  const int push_id = num_lazy_pushes_++;
  lazy_push_infos_.push_back(info);
  return integer_trail_.EnqueueWithLazyReason(
      i_lit, push_id, /*propagation_slack=*/IntegerValue(0), this);
}

void ReservoirTimeTabling::Explain(int id, IntegerLiteral /*to_explain*/,
                                   IntegerReason* reason) {
  LazyPushInfo& info = lazy_push_infos_[id];
  auto& literals_at_false = integer_trail_.ClearedMutableTmpLiterals();
  auto& integer_literals = integer_trail_.ClearedMutableTmpIntegerLiterals();

  if (info.cache_lit_start >= 0) {
    ++num_cached_explanations_;
    literals_at_false.assign(cached_reason_lits_.begin() + info.cache_lit_start,
                             cached_reason_lits_.begin() +
                                 info.cache_lit_start + info.cache_lit_size);
    integer_literals.assign(cached_reason_ints_.begin() + info.cache_int_start,
                            cached_reason_ints_.begin() + info.cache_int_start +
                                info.cache_int_size);
    reason->boolean_literals_at_false = literals_at_false;
    reason->integer_literals = integer_literals;
    return;
  }

  const GlobalTrailIndex source_index{
      .level = info.decision_level,
      .bool_index = info.bool_trail_index,
      .integer_index = reason->index_at_propagation,
  };
  FillReasonForProfileAtGivenTime(info.time_point, info.event, info.slack,
                                  source_index, &literals_at_false,
                                  &integer_literals);
  enforcement_helper_.AddEnforcementReason(enforcement_id_, &literals_at_false);

  switch (info.kind) {
    case LazyPushKind::kIncreaseTimeMin: {
      const IntegerValue l0_min_d =
          integer_trail_.LevelZeroLowerBound(deltas_[info.event]);
      const IntegerValue cur_min_d =
          integer_trail_.LowerBound(deltas_[info.event]);
      const IntegerValue min_d = cur_min_d == l0_min_d
                                     ? cur_min_d
                                     : integer_trail_.LowerBoundBefore(
                                           deltas_[info.event], source_index);
      if (min_d > l0_min_d) {
        AddGreaterOrEqual(deltas_[info.event], min_d, &integer_literals);
      }
      if (trail_.Info(presences_[info.event].Variable()).level > 0) {
        literals_at_false.push_back(presences_[info.event].Negated());
      }
      break;
    }
    case LazyPushKind::kDecreaseTimeMax:
      break;
    case LazyPushKind::kDecreaseDeltaMax: {
      if (integer_trail_.LevelZeroUpperBound(times_[info.event]) >
          info.time_point) {
        AddLowerOrEqual(times_[info.event], info.time_point, &integer_literals);
      }
      if (trail_.Info(presences_[info.event].Variable()).level > 0) {
        literals_at_false.push_back(presences_[info.event].Negated());
      }
      break;
    }
  }

  // Cache explanation for repeat conflict-analysis lookups of the same push
  // (bounded per restart; cleared once num_lazy_pushes_ reverts to 0).
  constexpr int64_t kMaxCachedEntries = 1 << 20;
  if (static_cast<int64_t>(cached_reason_lits_.size() +
                           cached_reason_ints_.size() +
                           literals_at_false.size() +
                           integer_literals.size()) <= kMaxCachedEntries) {
    info.cache_lit_start = static_cast<int>(cached_reason_lits_.size());
    info.cache_lit_size = static_cast<int>(literals_at_false.size());
    info.cache_int_start = static_cast<int>(cached_reason_ints_.size());
    info.cache_int_size = static_cast<int>(integer_literals.size());
    cached_reason_lits_.insert(cached_reason_lits_.end(),
                               literals_at_false.begin(),
                               literals_at_false.end());
    cached_reason_ints_.insert(cached_reason_ints_.end(),
                               integer_literals.begin(),
                               integer_literals.end());
  }

  reason->boolean_literals_at_false = literals_at_false;
  reason->integer_literals = integer_literals;
}

// Note that a negative event will always be in the profile, even if its
// presence is still not settled.
bool ReservoirTimeTabling::TryToDecreaseMax(int event) {
  const IntegerValue min_d = integer_trail_.LowerBound(deltas_[event]);
  CHECK_LT(min_d, 0);
  const IntegerValue start = integer_trail_.LowerBound(times_[event]);
  const IntegerValue end = integer_trail_.UpperBound(times_[event]);
  const bool is_present = assignment_.LiteralIsTrue(presences_[event]);

  // We already tested for conflict in BuildProfile() for present fixed events.
  if (start == end && is_present) return true;

  // Find the profile rectangle that overlaps the start of the given event
  // using the cached O(1) index from BuildProfile() (falling back to binary
  // search only if a shared variable's bound moved mid-pass).
  DCHECK(std::is_sorted(profile_.begin(), profile_.end()));
  int rec_id = event_to_profile_index_[event];
  if (rec_id < 0 || rec_id >= static_cast<int>(profile_.size()) - 1 ||
      profile_[rec_id].start != start) {
    rec_id =
        std::upper_bound(profile_.begin(), profile_.end(), start,
                         [&](IntegerValue value, const ProfileRectangle& rect) {
                           return value < rect.start;
                         }) -
        profile_.begin() - 1;
  }

  // Fast O(1) check: if no rectangle at or after `start` overflows without
  // `event`, neither `end` nor `presences_[event]` can be pushed.
  const int best_rec = suffix_max_index_[rec_id];
  if (profile_[best_rec].height - min_d <= capacity_) return true;

  bool push_time = false;
  IntegerValue new_end = end;
  for (; profile_[rec_id].start < end; ++rec_id) {
    if (profile_[rec_id].height - min_d > capacity_) {
      new_end = profile_[rec_id].start;
      push_time = true;
      break;
    }
  }
  constexpr GlobalTrailIndex kCurrentTrail{std::numeric_limits<int>::max(),
                                           std::numeric_limits<int>::max(),
                                           std::numeric_limits<int>::max()};
  if (!push_time) {
    // Overflow occurs at or after `end`: time cannot be tightened, but an
    // optional negative event must be present.
    if (is_present) return true;
    const IntegerValue peak_time =
        best_rec + 1 < static_cast<int>(profile_.size()) - 1
            ? profile_[best_rec + 1].start - 1
            : profile_[best_rec].start;
    const IntegerValue slack =
        (profile_[best_rec].height - min_d) - (capacity_ + 1);
    FillReasonForProfileAtGivenTime(peak_time, event, slack, kCurrentTrail,
                                    &literal_reason_, &integer_reason_);
    ++num_presence_pushes_;
    return enforcement_helper_.EnqueueLiteral(
        enforcement_id_, presences_[event], literal_reason_, integer_reason_);
  }

  // NOTE(user): I don't think this is possible since it would have been
  // detected at profile construction, but then, since the bound might have been
  // updated, better be defensive.
  if (new_end < start) {
    FillReasonForProfileAtGivenTime(new_end, event, /*slack=*/IntegerValue(0),
                                    kCurrentTrail, &literal_reason_,
                                    &integer_reason_);
    AddGreaterOrEqual(times_[event], new_end + 1, &integer_reason_);
    return enforcement_helper_.ReportConflict(enforcement_id_, literal_reason_,
                                              integer_reason_);
  }

  const IntegerValue slack =
      (profile_[rec_id].height - min_d) - (capacity_ + 1);
  // First, the task MUST be present, otherwise we have a conflict.
  if (!is_present) {
    FillReasonForProfileAtGivenTime(new_end, event, slack, kCurrentTrail,
                                    &literal_reason_, &integer_reason_);
    ++num_presence_pushes_;
    if (!enforcement_helper_.EnqueueLiteral(enforcement_id_, presences_[event],
                                            literal_reason_, integer_reason_)) {
      return false;
    }
    ++num_time_decreases_;
    return enforcement_helper_.Enqueue(enforcement_id_,
                                       times_[event].LowerOrEqual(new_end),
                                       literal_reason_, integer_reason_);
  }

  // Push new_end lazily. Note that we don't need the presence reason.
  ++num_time_decreases_;
  return EnqueueLazy(times_[event].LowerOrEqual(new_end),
                     {.time_point = new_end,
                      .slack = slack,
                      .event = event,
                      .kind = LazyPushKind::kDecreaseTimeMax});
}

bool ReservoirTimeTabling::TryToIncreaseMin(int event) {
  const IntegerValue min_d = integer_trail_.LowerBound(deltas_[event]);
  CHECK_GT(min_d, 0);
  const IntegerValue start = integer_trail_.LowerBound(times_[event]);
  const IntegerValue end = integer_trail_.UpperBound(times_[event]);
  const bool is_present = assignment_.LiteralIsTrue(presences_[event]);

  // We already tested for conflict in BuildProfile() for present fixed events.
  if (start == end && is_present) return true;

  // Find the profile rectangle containing the end of the given event.
  // Present events already have their O(1) index cached from BuildProfile().
  DCHECK(std::is_sorted(profile_.begin(), profile_.end()));
  int rec_id = is_present ? event_to_profile_index_[event] : -1;
  if (rec_id < 0 || rec_id >= static_cast<int>(profile_.size()) - 1 ||
      profile_[rec_id].start != end) {
    rec_id =
        std::upper_bound(profile_.begin(), profile_.end(), end,
                         [&](IntegerValue value, const ProfileRectangle& rect) {
                           return value < rect.start;
                         }) -
        profile_.begin() - 1;
  }

  if (!is_present) {
    // An optional positive event is not in the profile. If any peak at or
    // after `end` overflows with `min_d`, the event cannot occur.
    const int best_rec = suffix_max_index_[rec_id];
    if (profile_[best_rec].height + min_d <= capacity_) return true;

    const IntegerValue peak_time =
        best_rec + 1 < static_cast<int>(profile_.size()) - 1
            ? profile_[best_rec + 1].start - 1
            : std::max(end, profile_[best_rec].start);
    const IntegerValue slack =
        profile_[best_rec].height + min_d - (capacity_ + 1);
    constexpr GlobalTrailIndex kCurrentTrail{std::numeric_limits<int>::max(),
                                             std::numeric_limits<int>::max(),
                                             std::numeric_limits<int>::max()};
    FillReasonForProfileAtGivenTime(peak_time, event, slack, kCurrentTrail,
                                    &literal_reason_, &integer_reason_);
    if (integer_trail_.LevelZeroUpperBound(times_[event]) > peak_time) {
      AddLowerOrEqual(times_[event], peak_time, &integer_reason_);
    }
    if (min_d > integer_trail_.LevelZeroLowerBound(deltas_[event])) {
      AddGreaterOrEqual(deltas_[event], min_d, &integer_reason_);
    }
    ++num_presence_pushes_;
    return enforcement_helper_.EnqueueLiteral(enforcement_id_,
                                              presences_[event].Negated(),
                                              literal_reason_, integer_reason_);
  }

  bool push = false;
  IntegerValue new_start = start;
  IntegerValue slack(0);
  if (profile_[rec_id].height + min_d > capacity_ &&
      profile_[rec_id].start < end) {
    // It must be at end in this case.
    push = true;
    new_start = end;
  }
  if (!push) {
    for (; profile_[rec_id].start > start; --rec_id) {
      if (profile_[rec_id - 1].height + min_d > capacity_) {
        new_start = profile_[rec_id].start;
        if (new_start <= start) break;
        slack = profile_[rec_id - 1].height + min_d - (capacity_ + 1);
        push = true;
        break;
      }
    }
  }
  if (!push) return true;

  // The reason is simply the capacity at new_start - 1.
  ++num_time_increases_;
  DCHECK_LT(start, new_start);
  return EnqueueLazy(times_[event].GreaterOrEqual(new_start),
                     {.time_point = new_start - 1,
                      .slack = slack,
                      .event = event,
                      .kind = LazyPushKind::kIncreaseTimeMin});
}

bool ReservoirTimeTabling::TryToDecreaseDeltaMax(int event) {
  DCHECK(assignment_.LiteralIsTrue(presences_[event]));
  const IntegerValue min_d = integer_trail_.LowerBound(deltas_[event]);
  const IntegerValue max_d = integer_trail_.UpperBound(deltas_[event]);
  DCHECK_LT(min_d, max_d);
  const IntegerValue end = integer_trail_.UpperBound(times_[event]);

  DCHECK(std::is_sorted(profile_.begin(), profile_.end()));
  int rec_id = min_d > 0 ? event_to_profile_index_[event] : -1;
  if (rec_id < 0 || rec_id >= static_cast<int>(profile_.size()) - 1 ||
      profile_[rec_id].start != end) {
    rec_id =
        std::upper_bound(profile_.begin(), profile_.end(), end,
                         [&](IntegerValue value, const ProfileRectangle& rect) {
                           return value < rect.start;
                         }) -
        profile_.begin() - 1;
  }

  // Event `event` is present and occurs at or before `end`, so it is included
  // in profile_[best_rec] with contribution `min_d` (whether min_d > 0, == 0,
  // or < 0). Thus L(peak_time) >= (height - min_d) + delta_e <= capacity_.
  const int best_rec = suffix_max_index_[rec_id];
  const IntegerValue profile_without_event = profile_[best_rec].height - min_d;
  if (profile_without_event + max_d <= capacity_) return true;

  const IntegerValue new_max_d = capacity_ - profile_without_event;
  const IntegerValue peak_time =
      best_rec + 1 < static_cast<int>(profile_.size()) - 1
          ? profile_[best_rec + 1].start - 1
          : std::max(end, profile_[best_rec].start);
  ++num_delta_decreases_;
  return EnqueueLazy(deltas_[event].LowerOrEqual(new_max_d),
                     {.time_point = peak_time,
                      .slack = IntegerValue(0),
                      .event = event,
                      .kind = LazyPushKind::kDecreaseDeltaMax});
}

TimeTablingPerTask::TimeTablingPerTask(AffineExpression capacity,
                                       SchedulingConstraintHelper* helper,
                                       SchedulingDemandHelper* demands,
                                       Model* model)
    : num_tasks_(helper->NumTasks()),
      capacity_(capacity),
      helper_(helper),
      demands_(demands),
      integer_trail_(model->GetOrCreate<IntegerTrail>()),
      time_limit_(model->GetOrCreate<TimeLimit>()) {
  // Each task may create at most two profile rectangles. Such patterns appear
  // if the profile is shaped like the Hanoi tower. The additional space is for
  // both extremities and the sentinels.
  profile_.reserve(2 * num_tasks_ + 4);

  num_profile_tasks_ = 0;
  profile_tasks_.resize(num_tasks_);
  in_profile_.assign(num_tasks_, false);

  initial_max_demand_ = IntegerValue(0);
  const bool capa_is_fixed = integer_trail_->IsFixed(capacity_);
  const IntegerValue capa_min = integer_trail_->LowerBound(capacity_);
  for (int t = 0; t < num_tasks_; ++t) {
    profile_tasks_[t] = t;

    if (capa_is_fixed && demands_->DemandMin(t) >= capa_min) {
      // TODO(user): This usually corresponds to a makespan interval.
      // We should just detect and propagate it separately as it would result
      // in a faster propagation.
      has_demand_equal_to_capacity_ = true;
      continue;
    }
    initial_max_demand_ = std::max(initial_max_demand_, demands_->DemandMax(t));
  }
}

void TimeTablingPerTask::RegisterWith(GenericLiteralWatcher* watcher) {
  const int id = watcher->Register(this);
  helper_->WatchAllTasks(id);
  watcher->WatchUpperBound(capacity_.var, id);
  for (int t = 0; t < num_tasks_; t++) {
    watcher->WatchLowerBound(demands_->Demands()[t], id);
  }
  watcher->RegisterReversibleInt(id, &num_profile_tasks_);

  // Changing the times or pushing task absence might have side effects on the
  // other intervals, so we would need to be called again in this case.
  watcher->NotifyThatPropagatorMayNotReachFixedPointInOnePass(id);
}

// Note that we rely on being called again to reach a fixed point.
bool TimeTablingPerTask::Propagate() {
  if (!helper_->IsEnforced()) return true;
  // This can fail if the profile exceeds the resource capacity.
  if (!BuildProfile()) return false;

  // Update the minimum start times.
  if (!SweepAllTasks()) return false;

  // We reuse the same profile, but reversed, to update the maximum end times.
  if (!helper_->SynchronizeAndSetTimeDirection(false)) return false;
  ReverseProfile();

  // Update the maximum end times (reversed problem).
  if (!SweepAllTasks()) return false;

  return true;
}

bool TimeTablingPerTask::BuildProfile() {
  if (!helper_->SynchronizeAndSetTimeDirection(true)) return false;

  // Update the set of tasks that contribute to the profile. Tasks that were
  // contributing are still part of the profile so we only need to check the
  // other tasks.
  for (int i = num_profile_tasks_; i < num_tasks_; ++i) {
    const int t = profile_tasks_[i];
    if (helper_->IsPresent(t) && helper_->StartMax(t) < helper_->EndMin(t)) {
      std::swap(profile_tasks_[i], profile_tasks_[num_profile_tasks_]);
      num_profile_tasks_++;
    }
  }

  // Cache the demand min and profile membership. If not in profile, it will be
  // zero / false.
  in_profile_.assign(num_tasks_, false);
  cached_demands_min_.assign(num_tasks_, 0);
  absl::Span<IntegerValue> demands_min = absl::MakeSpan(cached_demands_min_);
  for (int i = 0; i < num_profile_tasks_; ++i) {
    const int t = profile_tasks_[i];
    in_profile_[t] = true;
    demands_min[t] = demands_->DemandMin(t);
  }

  // Build the profile.
  // ------------------
  profile_.clear();

  // Start and height of the highest profile rectangle.
  IntegerValue max_height = 0;
  IntegerValue max_height_start = kMinIntegerValue;

  // Start and height of the currently built profile rectangle.
  IntegerValue current_start = kMinIntegerValue;
  IntegerValue height_at_start = IntegerValue(0);
  IntegerValue current_height = IntegerValue(0);

  // Any profile height <= relevant_height is not really relevant since
  // nothing can be pushed. So we artificially put zero or one (if there is a
  // makespan interval) in the profile instead. This allows having a lot fewer
  // "rectangles" in a profile for exactly the same propagation!
  const IntegerValue relevant_height =
      integer_trail_->UpperBound(capacity_) - initial_max_demand_;
  const IntegerValue default_non_relevant_height =
      has_demand_equal_to_capacity_ ? 1 : 0;

  const auto& by_negated_start_max = helper_->TaskByIncreasingNegatedStartMax();
  const auto& by_end_min = helper_->TaskByIncreasingEndMin();

  // Next start/end of the compulsory parts to be processed. Note that only
  // the tasks for which IsInProfile() is true must be considered.
  int next_start = num_tasks_ - 1;
  int next_end = 0;
  const int num_tasks = num_tasks_;
  while (next_end < num_tasks) {
    IntegerValue time = by_end_min[next_end].time;
    if (next_start >= 0) {
      time = std::min(time, -by_negated_start_max[next_start].time);
    }

    // Process the starting compulsory parts.
    while (next_start >= 0 && -by_negated_start_max[next_start].time == time) {
      const int t = by_negated_start_max[next_start].task_index;
      current_height += demands_min[t];
      --next_start;
    }

    // Process the ending compulsory parts.
    while (next_end < num_tasks && by_end_min[next_end].time == time) {
      const int t = by_end_min[next_end].task_index;
      current_height -= demands_min[t];
      ++next_end;
    }

    if (current_height > max_height) {
      max_height = current_height;
      max_height_start = time;
    }

    IntegerValue effective_height = current_height;
    if (effective_height > 0 && effective_height <= relevant_height) {
      effective_height = default_non_relevant_height;
    }

    // Insert a new profile rectangle if any.
    if (effective_height != height_at_start) {
      profile_.emplace_back(current_start, height_at_start);
      current_start = time;
      height_at_start = effective_height;
    }
  }

  // Build the last profile rectangle.
  DCHECK_GE(current_height, 0);
  profile_.emplace_back(current_start, IntegerValue(0));

  // Add a sentinel to simplify the algorithm.
  profile_.emplace_back(kMaxIntegerValue, IntegerValue(0));

  // Save max_height.
  profile_max_height_ = max_height;

  // Increase the capacity variable if required.
  return IncreaseCapacity(max_height_start, profile_max_height_);
}

void TimeTablingPerTask::ReverseProfile() {
  // We keep the sentinels unchanged.
  std::reverse(profile_.begin() + 1, profile_.end() - 1);
  for (int i = 1; i + 1 < profile_.size(); ++i) {
    profile_[i].start = -profile_[i].start;
    profile_[i].height = profile_[i + 1].height;
  }
}

bool TimeTablingPerTask::SweepAllTasks() {
  DeterministicTimer<{.scale = 3.5e-08, .offset = 4.9e-07}> timer(time_limit_);
  // We can start at one since the first sentinel can always be skipped.
  int profile_index = 1;
  const IntegerValue capa_max = CapacityMax();
  for (const auto& [t, time] : helper_->TaskByIncreasingStartMin()) {
    timer.Advance(1);
    // TODO(user): On some problems, a big chunk of the time is spent just
    // checking these conditions below because it requires indirect memory
    // access to fetch the demand/size/presence/start ...
    if (helper_->IsAbsent(t)) continue;
    if (helper_->SizeMin(t) == 0) continue;

    // A profile rectangle is in conflict with the task if its height exceeds
    // conflict_height.
    const IntegerValue conflict_height = capa_max - demands_->DemandMin(t);
    IntegerValue min_relevant_height = conflict_height;
    // If the task is in the profile, its compulsory part already contributes
    // DemandMin(t) to the profile height. SweepTask() can still lower
    // DemandMax(t) when height - DemandMin(t) + DemandMax(t) > capa_max, i.e.,
    // when height > capa_max - (DemandMax(t) - DemandMin(t)).
    if (IsInProfile(t)) {
      const IntegerValue delta =
          demands_->DemandMax(t) - demands_->DemandMin(t);
      min_relevant_height = std::min(min_relevant_height, capa_max - delta);
    }

    // TODO(user): This is never true when we have a makespan interval with
    // demand equal to the capacity. Find a simple way to detect when there is
    // no need to scan a task.
    if (min_relevant_height >= profile_max_height_) continue;

    if (!SweepTask(t, time, conflict_height, &profile_index)) return false;
  }

  return true;
}

bool TimeTablingPerTask::SweepTask(int task_id, IntegerValue initial_start_min,
                                   IntegerValue conflict_height,
                                   int* profile_index) {
  const IntegerValue start_max = helper_->StartMax(task_id);
  const IntegerValue initial_end_min = helper_->EndMin(task_id);

  // Find the profile rectangle that overlaps the minimum start time of task_id.
  // The sentinel prevents out of bounds exceptions.
  DCHECK(std::is_sorted(profile_.begin(), profile_.end()));
  while (profile_[*profile_index].start <= initial_start_min) {
    ++*profile_index;
  }
  int rec_id = *profile_index - 1;

  // Last time point during which task_id was in conflict with a profile
  // rectangle before being pushed.
  IntegerValue explanation_start_time = kMinIntegerValue;

  // Push the task from left to right until it does not overlap any conflicting
  // rectangle. Pushing the task may push the end of its compulsory part on the
  // right but will not change its start. The main loop of the propagator will
  // take care of rebuilding the profile with these possible changes and to
  // propagate again in order to reach the timetabling consistency or to fail if
  // the profile exceeds the resource capacity.
  //
  // For optimization purposes we have a separate code if the task is in the
  // profile or not.
  IntegerValue new_start_min = initial_start_min;
  if (IsInProfile(task_id)) {
    DCHECK_LE(start_max, initial_end_min);
    for (; profile_[rec_id].start < start_max; ++rec_id) {
      // If the profile rectangle is not conflicting, go to the next rectangle.
      if (profile_[rec_id].height <= conflict_height) continue;

      // Compute the next minimum start and end times of task_id. The variables
      // are not updated yet.
      new_start_min = profile_[rec_id + 1].start;  // i.e. profile_[rec_id].end
      if (start_max < new_start_min) {
        // Because the task is part of the profile, we cannot push it further.
        new_start_min = start_max;
        explanation_start_time = start_max - 1;
        break;
      }
      explanation_start_time = new_start_min - 1;
    }

    // Since the task is part of the profile, try to lower its demand max
    // if possible.
    const IntegerValue delta =
        demands_->DemandMax(task_id) - demands_->DemandMin(task_id);
    if (delta > 0) {
      const IntegerValue threshold = CapacityMax() - delta;
      if (profile_[rec_id].start > start_max) --rec_id;
      for (; profile_[rec_id].start < initial_end_min; ++rec_id) {
        DCHECK_GT(profile_[rec_id + 1].start, start_max);
        if (profile_[rec_id].height <= threshold) continue;
        const IntegerValue new_max = CapacityMax() - profile_[rec_id].height +
                                     demands_->DemandMin(task_id);

        // Note that the task_id is already part of the profile reason, so
        // there is nothing else needed.
        helper_->ResetReason();
        const IntegerValue time = std::max(start_max, profile_[rec_id].start);
        AddProfileReason(task_id, time, time + 1, CapacityMax());
        if (capacity_.var != kNoIntegerVariable) {
          helper_->AddIntegerReason(
              integer_trail_->UpperBoundAsLiteral(capacity_.var));
        }
        if (!helper_->PushIntegerLiteralIfTaskPresent(
                task_id, demands_->Demands()[task_id].LowerOrEqual(new_max))) {
          return false;
        }
      }
    }
  } else {
    IntegerValue limit = initial_end_min;
    const IntegerValue size_min = helper_->SizeMin(task_id);
    for (; profile_[rec_id].start < limit; ++rec_id) {
      // If the profile rectangle is not conflicting, go to the next rectangle.
      if (profile_[rec_id].height <= conflict_height) continue;

      // Compute the next minimum start and end times of task_id. The variables
      // are not updated yet.
      new_start_min = profile_[rec_id + 1].start;  // i.e. profile_[rec_id].end
      if (profile_[rec_id].start < initial_end_min) {
        explanation_start_time = std::min(new_start_min, initial_end_min) - 1;
      }

      if (new_start_min > start_max) {
        // We have a conflict. We optimize the reason a bit.
        new_start_min = std::max(profile_[rec_id].start + 1, start_max + 1);
        explanation_start_time =
            std::min(explanation_start_time, new_start_min - 1);
        break;
      }

      // If we had the sentinel we would have hit break in the if above, so
      // we can compute this without overflow.
      limit = std::max(limit, new_start_min + size_min);
    }
  }

  if (new_start_min == initial_start_min) return true;
  return UpdateStartingTime(task_id, explanation_start_time, new_start_min);
}

bool TimeTablingPerTask::UpdateStartingTime(int task_id, IntegerValue left,
                                            IntegerValue right) {
  DCHECK_LT(left, right);
  helper_->ResetReason();
  AddProfileReason(task_id, left, right,
                   CapacityMax() - demands_->DemandMin(task_id));
  if (capacity_.var != kNoIntegerVariable) {
    helper_->AddIntegerReason(
        integer_trail_->UpperBoundAsLiteral(capacity_.var));
  }

  // State of the task to be pushed.
  helper_->AddEndMinReason(task_id, left + 1);
  helper_->AddSizeMinReason(task_id);
  demands_->AddDemandMinReason(task_id);

  // Explain the increase of the minimum start and end times.
  return helper_->IncreaseStartMin(task_id, right);
}

// TODO(user): there is more room for improvements in the reason.
// Note that compared to the "easiest" reason (mode == 2) this doesn't seem
// to help much. Still the more relaxed the reason, the better it should be.
void TimeTablingPerTask::AddProfileReason(int task_id, IntegerValue left,
                                          IntegerValue right,
                                          IntegerValue capacity_threshold) {
  DeterministicTimer<{.scale = 5.8e-09, .offset = 4.7e-07}> timer(
      time_limit_, num_profile_tasks_);
  IntegerValue sum_of_demand(0);

  // We optimize a bit the reason depending on the case.
  int mode;
  DCHECK_GT(right, left);
  DCHECK(task_id >= 0 || left + 1 == right);
  if (left + 1 == right) {
    // Here we can easily remove extra tasks if the demand is already high
    // enough.
    mode = 0;
  } else if (right - left < helper_->SizeMin(task_id) + 2) {
    // In this case, only the profile in [left, left + 1) and [right - 1, right)
    // is enough to push the task. We don't care about what happens in the
    // middle since the task will not fit.
    mode = 1;
  } else {
    mode = 2;
  }

  for (int i = 0; i < num_profile_tasks_; ++i) {
    const int t = profile_tasks_[i];
    if (t != task_id && cached_demands_min_[t] == 0) continue;

    // Do not consider the task if it does not overlap for sure (left, right).
    const IntegerValue start_max = helper_->StartMax(t);
    if (right <= start_max) continue;
    const IntegerValue end_min = helper_->EndMin(t);
    if (end_min <= left) continue;

    helper_->AddPresenceReason(t);

    // Note that we exclude the demand min for the task we push.
    // If we push the demand_max, we don't need it. And otherwise the task_id
    // shouldn't be part of the profile anyway.
    if (t != task_id) demands_->AddDemandMinReason(t);

    if (mode == 0) {
      helper_->AddStartMaxReason(t, left);
      helper_->AddEndMinReason(t, right);

      // No need to include more tasks if we have enough demand already.
      //
      // TODO(user): Improve what task we "exclude" instead of always taking
      // the last ones? Note however that profile_tasks_ should be in order in
      // which tasks have a mandatory part.
      sum_of_demand += demands_->DemandMin(t);
      if (sum_of_demand > capacity_threshold) break;
    } else if (mode == 1) {
      helper_->AddStartMaxReason(t, start_max <= left ? left : right - 1);
      helper_->AddEndMinReason(t, end_min >= right ? right : left + 1);
    } else {
      helper_->AddStartMaxReason(t, std::max(left, start_max));
      helper_->AddEndMinReason(t, std::min(right, end_min));
    }
  }
}

bool TimeTablingPerTask::IncreaseCapacity(IntegerValue time,
                                          IntegerValue new_min) {
  if (new_min <= CapacityMin()) return true;

  // No need to push further than this. It will result in a conflict anyway,
  // and we can optimize the reason a bit.
  new_min = std::min(CapacityMax() + 1, new_min);

  helper_->ResetReason();
  AddProfileReason(-1, time, time + 1, new_min);
  if (capacity_.var == kNoIntegerVariable) {
    return helper_->ReportConflict();
  }
  return helper_->PushIntegerLiteral(capacity_.GreaterOrEqual(new_min));
}

}  // namespace sat
}  // namespace operations_research
