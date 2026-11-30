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

#include "ortools/util/sorted_interval_list.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <ostream>
#include <string>
#include <utility>
#include <vector>

#include "absl/container/inlined_vector.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/numeric/int128.h"
#include "absl/strings/str_format.h"
#include "absl/types/span.h"
#include "ortools/base/types.h"
#include "ortools/util/saturated_arithmetic.h"

namespace operations_research {

std::string ClosedInterval::DebugString() const {
  if (start == end) return absl::StrFormat("[%d]", start);
  return absl::StrFormat("[%d,%d]", start, end);
}

bool IntervalsAreSortedAndNonAdjacent(
    absl::Span<const ClosedInterval> intervals) {
  for (int i = 1; i < intervals.size(); ++i) {
    const ClosedInterval& prev = intervals[i - 1];
    const ClosedInterval& curr = intervals[i];
    if (prev.start > prev.end) return false;
    // First test make sure that prev.end + 1 will not overflow.
    if (prev.end == kint64max || prev.end + 1 >= curr.start) {
      return false;
    }
  }
  return intervals.empty() ? true
                           : intervals.back().start <= intervals.back().end;
}

namespace {

template <class Intervals>
std::string IntervalsAsString(const Intervals& intervals) {
  std::string result;
  for (ClosedInterval interval : intervals) {
    result += interval.DebugString();
  }
  if (result.empty()) result = "[]";
  return result;
}

void SortAndRemoveInvalidIntervals(
    absl::InlinedVector<ClosedInterval, 1>* intervals) {
  intervals->erase(std::remove_if(intervals->begin(), intervals->end(),
                                  [](const ClosedInterval& interval) {
                                    return interval.start > interval.end;
                                  }),
                   intervals->end());
  std::sort(intervals->begin(), intervals->end());
}

// Transforms a sorted list of intervals in a sorted DISJOINT list for which
// IntervalsAreSortedAndNonAdjacent() would return true.
void UnionOfSortedIntervals(absl::InlinedVector<ClosedInterval, 1>* intervals) {
  DCHECK(std::is_sorted(intervals->begin(), intervals->end()));
  const int size = intervals->size();
  if (size == 0) return;

  int new_size = 1;
  for (int i = 1; i < size; ++i) {
    const ClosedInterval& current = (*intervals)[i];
    const int64_t end = (*intervals)[new_size - 1].end;
    if (end == kint64max || current.start <= end + 1) {
      (*intervals)[new_size - 1].end = std::max(current.end, end);
      continue;
    }
    (*intervals)[new_size++] = current;
  }
  intervals->resize(new_size);

  // This is important for InlinedVector in the case the result is a single
  // intervals.
  intervals->shrink_to_fit();
  DCHECK(IntervalsAreSortedAndNonAdjacent(*intervals));
}

}  // namespace

// TODO(user): Use MathUtil::CeilOfRatio / FloorOfRatio instead.
namespace {
int64_t CeilRatio(int64_t value, int64_t positive_coeff) {
  DCHECK_GT(positive_coeff, 0);
  const int64_t result = value / positive_coeff;
  const int64_t adjust = static_cast<int64_t>(result * positive_coeff < value);
  return result + adjust;
}

int64_t FloorRatio(int64_t value, int64_t positive_coeff) {
  DCHECK_GT(positive_coeff, 0);
  const int64_t result = value / positive_coeff;
  const int64_t adjust = static_cast<int64_t>(result * positive_coeff > value);
  return result - adjust;
}
}  // namespace

std::ostream& operator<<(std::ostream& out, const ClosedInterval& interval) {
  return out << interval.DebugString();
}

std::ostream& operator<<(std::ostream& out,
                         const std::vector<ClosedInterval>& intervals) {
  return out << IntervalsAsString(intervals);
}

std::ostream& operator<<(std::ostream& out, const Domain& domain) {
  return out << IntervalsAsString(domain);
}

Domain::Domain(int64_t value) : intervals_({{value, value}}) {}

// NOTE(user): We spare significant time if we use an initializer here, because
// InlineVector<1> is able to recognize the fast path or "exactly one element".
// I was unable to obtain the same performance with any other recipe, I always
// had at least 1 more cycle. See BM_SingleIntervalDomainConstructor.
// Since the constructor takes very few cycles (most likely less than 10),
// that's quite significant.
namespace {
inline ClosedInterval UncheckedClosedInterval(int64_t s, int64_t e) {
  ClosedInterval i;
  i.start = s;
  i.end = e;
  return i;
}
}  // namespace

Domain::Domain(int64_t left, int64_t right)
    : intervals_({UncheckedClosedInterval(left, right)}) {
  if (left > right) intervals_.clear();
}

Domain Domain::AllValues() { return Domain(kint64min, kint64max); }

Domain Domain::LowerOrEqual(int64_t value) { return Domain(kint64min, value); }

Domain Domain::GreaterOrEqual(int64_t value) {
  return Domain(value, kint64max);
}

Domain Domain::FromValues(std::vector<int64_t> values) {
  std::sort(values.begin(), values.end());
  Domain result;
  for (const int64_t v : values) {
    if (result.intervals_.empty() || v > result.intervals_.back().end + 1) {
      result.intervals_.push_back({v, v});
    } else {
      result.intervals_.back().end = v;
    }
    if (result.intervals_.back().end == kint64max) {
      break;
    }
  }
  return result;
}

Domain Domain::FromIntervals(absl::Span<const ClosedInterval> intervals) {
  Domain result;
  result.intervals_.assign(intervals.begin(), intervals.end());
  SortAndRemoveInvalidIntervals(&result.intervals_);
  UnionOfSortedIntervals(&result.intervals_);
  return result;
}

Domain Domain::FromFlatSpanOfIntervals(
    absl::Span<const int64_t> flat_intervals) {
  DCHECK(flat_intervals.size() % 2 == 0) << flat_intervals.size();
  Domain result;
  result.intervals_.reserve(flat_intervals.size() / 2);
  for (int i = 0; i < flat_intervals.size(); i += 2) {
    result.intervals_.push_back({flat_intervals[i], flat_intervals[i + 1]});
  }
  SortAndRemoveInvalidIntervals(&result.intervals_);
  UnionOfSortedIntervals(&result.intervals_);
  return result;
}

Domain Domain::FromFlatIntervals(const std::vector<int64_t>& flat_intervals) {
  return FromFlatSpanOfIntervals(absl::MakeSpan(flat_intervals));
}

Domain Domain::FromVectorIntervals(
    const std::vector<std::vector<int64_t>>& intervals) {
  Domain result;
  for (const std::vector<int64_t>& interval : intervals) {
    if (interval.size() == 1) {
      result.intervals_.push_back({interval[0], interval[0]});
    } else {
      DCHECK_EQ(interval.size(), 2);
      result.intervals_.push_back({interval[0], interval[1]});
    }
  }
  SortAndRemoveInvalidIntervals(&result.intervals_);
  UnionOfSortedIntervals(&result.intervals_);
  return result;
}

bool Domain::IsEmpty() const { return intervals_.empty(); }

bool Domain::IsFixed() const { return Min() == Max(); }

int64_t Domain::Size() const {
  int64_t size = 0;
  for (const ClosedInterval interval : intervals_) {
    size = operations_research::CapAdd(
        size, operations_research::CapSub(interval.end, interval.start));
  }
  // Because the intervals are closed on both side above, with miss 1 per
  // interval.
  size = operations_research::CapAdd(size, intervals_.size());
  return size;
}

int64_t Domain::Min() const {
  DCHECK(!IsEmpty());
  return intervals_.front().start;
}

int64_t Domain::Max() const {
  DCHECK(!IsEmpty());
  return intervals_.back().end;
}

int64_t Domain::SmallestValue() const {
  DCHECK(!IsEmpty());
  int64_t result = Min();
  for (const ClosedInterval interval : intervals_) {
    if (interval.start <= 0 && interval.end >= 0) return 0;
    for (const int64_t b : {interval.start, interval.end}) {
      if (b > 0 && b <= std::abs(result)) result = b;
      if (b < 0 && -b < std::abs(result)) result = b;
    }
  }
  return result;
}

Domain Domain::PartAroundZero() const {
  for (const ClosedInterval interval : intervals_) {
    if (interval.start <= 0 && interval.end >= 0) {
      return Domain(interval.start, interval.end);
    }
  }
  return Domain();
}

// TODO(user): Use std::upper_bound() like in ValueAtOrBefore() ?
int64_t Domain::ClosestValue(int64_t wanted) const {
  DCHECK(!IsEmpty());
  if (wanted <= intervals_[0].start) {
    return intervals_[0].start;
  }
  int64_t best_point;
  int64_t best_distance;
  for (const ClosedInterval interval : intervals_) {
    if (interval.start <= wanted && wanted <= interval.end) {
      return wanted;
    } else if (interval.start >= wanted) {
      return CapSub(interval.start, wanted) <= best_distance ? interval.start
                                                             : best_point;
    } else {
      best_point = interval.end;
      best_distance = CapSub(wanted, interval.end);
    }
  }
  return best_point;
}

int64_t Domain::ValueAtOrBefore(int64_t input) const {
  // Because we only compare by start and there is no duplicate starts, this
  // should be the next interval after the one that has a chance to contains
  // value.
  auto it = std::upper_bound(intervals_.begin(), intervals_.end(),
                             ClosedInterval(input, input));
  if (it == intervals_.begin()) return input;
  --it;
  return input <= it->end ? input : it->end;
}

int64_t Domain::ValueAtOrAfter(int64_t input) const {
  // Because we only compare by start and there is no duplicate starts, this
  // should be the next interval after the one that has a chance to contains
  // value.
  auto it = std::upper_bound(intervals_.begin(), intervals_.end(),
                             ClosedInterval(input, input));
  if (it == intervals_.end()) return input;
  const int64_t candidate = it->start;
  if (it == intervals_.begin()) return candidate;
  --it;
  return input <= it->end ? input : candidate;
}

int64_t Domain::FixedValue() const {
  DCHECK(IsFixed());
  return intervals_.front().start;
}

bool Domain::Contains(int64_t value) const {
  // Because we only compare by start and there is no duplicate starts, this
  // should be the next interval after the one that has a chance to contains
  // value.
  auto it = std::upper_bound(intervals_.begin(), intervals_.end(),
                             ClosedInterval(value, value));
  if (it == intervals_.begin()) return false;
  --it;
  return value <= it->end;
}

// TODO(user): Deal with overflow.
int64_t Domain::Distance(int64_t value) const {
  int64_t min_distance = kint64max;
  for (const ClosedInterval interval : intervals_) {
    if (value >= interval.start && value <= interval.end) return 0;
    if (interval.start > value) {
      min_distance = std::min(min_distance, interval.start - value);
      break;
    } else {
      min_distance = value - interval.end;
    }
  }
  return min_distance;
}

bool Domain::IsIncludedIn(const Domain& domain) const {
  int i = 0;
  const auto& others = domain.intervals_;
  for (const ClosedInterval interval : intervals_) {
    // Find the unique interval in others that contains interval if any.
    for (; i < others.size() && interval.end > others[i].end; ++i) {
    }
    if (i == others.size()) return false;
    if (interval.start < others[i].start) return false;
  }
  return true;
}

bool Domain::OverlapsWith(const Domain& domain) const {
  const auto& a = intervals_;
  const auto& b = domain.intervals_;
  for (int i = 0, j = 0; i < a.size() && j < b.size();) {
    if (a[i].start <= b[j].start) {
      if (a[i].end < b[j].start) {
        // Empty intersection. We advance past the first interval.
        ++i;
      } else {  // a[i].end >= b[j].start
        return true;
      }
    } else {  // a[i].start > b[i].start.
      // We do the exact same thing as above, but swapping a and b.
      if (b[j].end < a[i].start) {
        ++j;
      } else {  // b[j].end >= a[i].start
        return true;
      }
    }
  }
  return false;
}

Domain Domain::Complement() const {
  Domain result;
  int64_t next_start = kint64min;
  result.intervals_.reserve(intervals_.size() + 1);
  for (const ClosedInterval& interval : intervals_) {
    if (interval.start != kint64min) {
      result.intervals_.push_back({next_start, interval.start - 1});
    }
    if (interval.end == kint64max) return result;
    next_start = interval.end + 1;
  }
  result.intervals_.push_back({next_start, kint64max});
  DCHECK(IntervalsAreSortedAndNonAdjacent(result.intervals_));
  return result;
}

Domain Domain::Negation() const {
  Domain result = *this;
  result.NegateInPlace();
  return result;
}

void Domain::NegateInPlace() {
  if (intervals_.empty()) return;
  std::reverse(intervals_.begin(), intervals_.end());
  if (intervals_.back().end == kint64min) {
    // corner-case
    intervals_.pop_back();
  }
  for (ClosedInterval& ref : intervals_) {
    std::swap(ref.start, ref.end);
    ref.start = ref.start == kint64min ? kint64max : -ref.start;
    ref.end = ref.end == kint64min ? kint64max : -ref.end;
  }
  DCHECK(IntervalsAreSortedAndNonAdjacent(intervals_));
}

Domain Domain::IntersectionWith(const Domain& domain) const {
  Domain result;
  const auto& a = intervals_;
  const auto& b = domain.intervals_;
  for (int i = 0, j = 0; i < a.size() && j < b.size();) {
    if (a[i].start <= b[j].start) {
      if (a[i].end < b[j].start) {
        // Empty intersection. We advance past the first interval.
        ++i;
      } else {  // a[i].end >= b[j].start
        // Non-empty intersection: push back the intersection of these two, and
        // advance past the first interval to finish.
        if (a[i].end <= b[j].end) {
          result.intervals_.push_back({b[j].start, a[i].end});
          ++i;
        } else {  // a[i].end > b[j].end.
          result.intervals_.push_back({b[j].start, b[j].end});
          ++j;
        }
      }
    } else {  // a[i].start > b[i].start.
      // We do the exact same thing as above, but swapping a and b.
      if (b[j].end < a[i].start) {
        ++j;
      } else {  // b[j].end >= a[i].start
        if (b[j].end <= a[i].end) {
          result.intervals_.push_back({a[i].start, b[j].end});
          ++j;
        } else {  // a[i].end > b[j].end.
          result.intervals_.push_back({a[i].start, a[i].end});
          ++i;
        }
      }
    }
  }
  DCHECK(IntervalsAreSortedAndNonAdjacent(result.intervals_));
  return result;
}

std::optional<int64_t> Domain::UniqueValueNotIn(const Domain& other) const {
  std::optional<int64_t> result;
  int i = 0;
  const auto& to_exclude = other.intervals_;
  for (auto [start, end] : intervals_) {
    while (start <= end) {
      // find the first interval with to_exclude[i].end >= start.
      while (i < to_exclude.size() && to_exclude[i].end < start) ++i;
      if (i < to_exclude.size()) {
        DCHECK_GE(to_exclude[i].end, start);
        if (to_exclude[i].start <= start) {
          if (to_exclude[i].end == kint64max) return result;
          start = to_exclude[i].end + 1;
          continue;
        }
        // Notice that if end > start, there will be no overflow here.
        if (end == start || to_exclude[i].start == start + 1) {
          if (result != std::nullopt) return std::nullopt;
          result = start;
          if (to_exclude[i].end == kint64max) return result;
          start = to_exclude[i].end + 1;
          continue;
        }
        return std::nullopt;
      } else if (end == start) {
        if (result != std::nullopt) return std::nullopt;
        result = start;
        break;  // Next interval.
      } else {
        return std::nullopt;
      }
    }
  }
  return result;
}

Domain Domain::UnionWith(const Domain& domain) const {
  Domain result;
  const auto& a = intervals_;
  const auto& b = domain.intervals_;
  result.intervals_.resize(a.size() + b.size());
  std::merge(a.begin(), a.end(), b.begin(), b.end(), result.intervals_.begin());
  UnionOfSortedIntervals(&result.intervals_);
  return result;
}

// TODO(user): Use a better algorithm.
Domain Domain::AdditionWith(const Domain& domain) const {
  Domain result;

  const auto& a = intervals_;
  const auto& b = domain.intervals_;
  result.intervals_.reserve(a.size() * b.size());
  for (const ClosedInterval& i : a) {
    for (const ClosedInterval& j : b) {
      if (i.start > 0 && j.start > 0) {
        if (AddOverflows(i.start, j.start)) continue;  // empty.
        result.intervals_.push_back({i.start + j.start, CapAdd(i.end, j.end)});
      } else if (i.end < 0 && j.end < 0) {
        if (AddOverflows(i.end, j.end)) continue;  // empty.
        result.intervals_.push_back({CapAdd(i.start, j.start), i.end + j.end});
      } else {
        result.intervals_.push_back(
            {CapAdd(i.start, j.start), CapAdd(i.end, j.end)});
      }
    }
  }

  // The sort is not needed if one of the list is of size 1.
  if (a.size() > 1 && b.size() > 1) {
    std::sort(result.intervals_.begin(), result.intervals_.end());
  }
  UnionOfSortedIntervals(&result.intervals_);
  return result;
}

Domain Domain::RelaxIfTooComplex() const {
  if (NumIntervals() > kDomainComplexityLimit) {
    return Domain(Min(), Max());
  } else {
    return *this;
  }
}

Domain Domain::MultiplicationBy(int64_t coeff, bool* exact) const {
  if (exact != nullptr) *exact = true;
  if (intervals_.empty()) return {};
  if (coeff == 0) return Domain(0);

  const int64_t abs_coeff = std::abs(coeff);
  const int64_t size_if_non_trivial = abs_coeff > 1 ? Size() : 0;
  if (size_if_non_trivial > kDomainComplexityLimit) {
    if (exact != nullptr) *exact = false;
    return ContinuousMultiplicationBy(coeff);
  }

  Domain result;
  if (abs_coeff > 1) {
    const int64_t max_value = kint64max / abs_coeff;
    const int64_t min_value = kint64min / abs_coeff;
    result.intervals_.reserve(size_if_non_trivial);
    for (const ClosedInterval& i : intervals_) {
      for (int64_t v = i.start;; ++v) {
        // We ignore anything that overflow.
        if (v >= min_value && v <= max_value) {
          // Because abs_coeff > 1, all new values are disjoint.
          const int64_t new_value = v * abs_coeff;
          result.intervals_.push_back({new_value, new_value});
        }

        // This is to avoid doing ++v when v is kint64max!
        if (v == i.end) break;
      }
    }
  } else {
    result = *this;
  }
  if (coeff < 0) result.NegateInPlace();
  return result;
}

Domain Domain::ContinuousMultiplicationBy(int64_t coeff) const {
  Domain result = *this;
  if (coeff < 0) {
    std::reverse(result.intervals_.begin(), result.intervals_.end());
    for (ClosedInterval& i : result.intervals_) {
      const int64_t new_start = CapProd(i.end, coeff);
      i.end = CapProd(i.start, coeff);
      i.start = new_start;
    }
  } else {
    for (ClosedInterval& i : result.intervals_) {
      i.start = CapProd(i.start, coeff);
      i.end = CapProd(i.end, coeff);
    }
  }
  UnionOfSortedIntervals(&result.intervals_);
  return result;
}

Domain Domain::ContinuousMultiplicationBy(const Domain& domain) const {
  Domain result;
  for (const ClosedInterval& i : this->intervals_) {
    for (const ClosedInterval& j : domain.intervals_) {
      ClosedInterval new_interval;
      const int64_t a = CapProd(i.start, j.start);
      const int64_t b = CapProd(i.end, j.end);
      const int64_t c = CapProd(i.start, j.end);
      const int64_t d = CapProd(i.end, j.start);
      new_interval.start = std::min({a, b, c, d});
      new_interval.end = std::max({a, b, c, d});
      result.intervals_.push_back(new_interval);
    }
  }
  std::sort(result.intervals_.begin(), result.intervals_.end());
  UnionOfSortedIntervals(&result.intervals_);
  return result;
}

Domain Domain::DivisionBy(int64_t coeff) const {
  CHECK_NE(coeff, 0);
  Domain result = *this;
  const int64_t abs_coeff = std::abs(coeff);
  for (ClosedInterval& i : result.intervals_) {
    i.start = i.start / abs_coeff;
    i.end = i.end / abs_coeff;
  }
  UnionOfSortedIntervals(&result.intervals_);
  if (coeff < 0) result.NegateInPlace();
  return result;
}

Domain Domain::InverseMultiplicationBy(const int64_t coeff) const {
  if (coeff == 0) {
    return Contains(0) ? Domain::AllValues() : Domain();
  }
  Domain result = *this;
  int new_size = 0;
  const int64_t abs_coeff = std::abs(coeff);
  for (const ClosedInterval& i : result.intervals_) {
    const int64_t start = CeilRatio(i.start, abs_coeff);
    const int64_t end = FloorRatio(i.end, abs_coeff);
    if (start > end) continue;
    if (new_size > 0 && start == result.intervals_[new_size - 1].end + 1) {
      result.intervals_[new_size - 1].end = end;
    } else {
      result.intervals_[new_size++] = {start, end};
    }
  }
  result.intervals_.resize(new_size);
  result.intervals_.shrink_to_fit();
  DCHECK(IntervalsAreSortedAndNonAdjacent(result.intervals_));
  if (coeff < 0) result.NegateInPlace();
  return result;
}

namespace {
Domain ModuloHelper(int64_t min, int64_t max, const Domain& modulo) {
  DCHECK_GT(min, 0);
  DCHECK_GT(modulo.Min(), 0);
  const int64_t max_mod = modulo.Max() - 1;

  // The min/max are exact if the modulo is fixed. Note that we could return the
  // exact domain with a potential hole but we currently don't.
  if (modulo.Min() == modulo.Max()) {
    const int64_t size = max - min;
    const int64_t v1 = min % modulo.Max();
    if (v1 + size > max_mod) return Domain(0, max_mod);
    return Domain(v1, v1 + size);
  }

  // TODO(user): This is a superset.
  return Domain(0, std::min(max, max_mod));
}
}  // namespace

Domain Domain::PositiveModuloBySuperset(const Domain& modulo) const {
  if (IsEmpty()) return Domain();
  CHECK_GT(modulo.Min(), 0);
  const int64_t max_mod = modulo.Max() - 1;
  if (Max() >= 0 && Min() <= 0) {
    return Domain(std::max(Min(), -max_mod), std::min(Max(), max_mod));
  }
  if (Min() > 0) {
    return ModuloHelper(Min(), Max(), modulo);
  }
  DCHECK_LT(Max(), 0);
  return ModuloHelper(-Max(), -Min(), modulo).Negation();
}

Domain Domain::DivisionBySuperset(const Domain& divisor) const {
  if (IsEmpty() || divisor.IsEmpty()) return Domain();
  // The division takes its extreme values either on the extreme values of the
  // dividend and the extreme values of the divisor or the closest the divisor
  // can be to zero.
  const auto positive_superset = [](int64_t lmin, int64_t lmax, int64_t rmin,
                                    int64_t rmax) {
    DCHECK_GT(rmin, 0);
    DCHECK_LE(rmin, rmax);
    return Domain(std::min(lmin / rmax, lmin / rmin),
                  std::max(lmax / rmin, lmax / rmax));
  };
  const auto negative_superset = [](int64_t lmin, int64_t lmax, int64_t rmin,
                                    int64_t rmax) {
    DCHECK_LT(rmax, 0);
    DCHECK_LE(rmin, rmax);
    const auto safe_div = [](int64_t a, int64_t b) {
      return (a == kint64min && b == -1) ? kint64max : a / b;
    };
    return Domain(std::min(safe_div(lmax, rmin), safe_div(lmax, rmax)),
                  std::max(safe_div(lmin, rmax), safe_div(lmin, rmin)));
  };
  if (divisor.Min() == 0 && divisor.Max() == 0) {
    return Domain();
  }
  if (divisor.Min() >= 0) {
    return positive_superset(Min(), Max(), std::max(divisor.Min(), int64_t{1}),
                             divisor.Max());
  }
  if (divisor.Max() <= 0) {
    return negative_superset(Min(), Max(), divisor.Min(),
                             std::min(divisor.Max(), int64_t{-1}));
  }
  return negative_superset(Min(), Max(), divisor.Min(),
                           divisor.ValueAtOrBefore(-1))
      .UnionWith(positive_superset(Min(), Max(), divisor.ValueAtOrAfter(1),
                                   divisor.Max()));
}

Domain Domain::SquareSuperset() const {
  if (IsEmpty()) return Domain();
  const Domain abs_domain =
      IntersectionWith({0, kint64max})
          .UnionWith(Negation().IntersectionWith({0, kint64max}));
  if (abs_domain.Size() >= kDomainComplexityLimit) {
    Domain result;
    result.intervals_.reserve(abs_domain.NumIntervals());
    for (const auto& interval : abs_domain) {
      result.intervals_.push_back(
          ClosedInterval(CapProd(interval.start, interval.start),
                         CapProd(interval.end, interval.end)));
    }
    UnionOfSortedIntervals(&result.intervals_);
    return result;
  } else {
    std::vector<int64_t> values;
    values.reserve(abs_domain.Size());
    for (const int64_t value : abs_domain.Values()) {
      values.push_back(CapProd(value, value));
    }
    return Domain::FromValues(std::move(values));
  }
}

namespace {
// Implementation of QuadraticSuperset() for a single interval.
ClosedInterval EvaluateQuadraticProdInterval(int64_t a, int64_t b, int64_t c,
                                             int64_t d, int64_t variable_min,
                                             int64_t variable_max) {
  // We have (a*x + b)(c*x + d) = a*c*x*x + (a*d + b*c)*x + b*d
  // The minimum or maximum is at x = -(a*d + b*c)/(2*a*c)
  //
  // The minimum and maximum of the expression happens when x is one of the
  // following:
  // - variable_min;
  // - variable_max;
  // - the closest domain value lower or equal to the parabola extreme;
  // - the closest domain value higher than the parabola extreme.

  const absl::int128 nominator =
      -absl::int128{a} * absl::int128{d} - absl::int128{b} * absl::int128{c};
  const absl::int128 denominator = absl::int128{a} * absl::int128{c};
  const absl::int128 evaluated_minimum_point = (nominator / denominator) / 2;

  const auto& evaluate = [&a, &b, &c, &d](const int64_t x) {
    return CapProd(CapAdd(CapProd(a, x), b), CapAdd(CapProd(c, x), d));
  };

  const int64_t at_min_x = evaluate(variable_min);
  const int64_t at_max_x = evaluate(variable_max);
  int64_t min_var = std::min(at_min_x, at_max_x);
  int64_t max_var = std::max(at_min_x, at_max_x);

  const int64_t point_at_minimum_64 =
      static_cast<int64_t>(evaluated_minimum_point);
  const int rounder = ((nominator > 0) == (denominator > 0) ? 1 : -1);

  if (point_at_minimum_64 >= variable_min &&
      point_at_minimum_64 <= variable_max) {
    const int64_t point1 = evaluate(point_at_minimum_64);
    min_var = std::min(min_var, point1);
    max_var = std::max(max_var, point1);
  }

  const int64_t point2_x = point_at_minimum_64 + rounder;
  if (point2_x >= variable_min && point2_x <= variable_max) {
    const int64_t point2 = evaluate(point2_x);
    min_var = std::min(min_var, point2);
    max_var = std::max(max_var, point2);
  }

  return ClosedInterval(min_var, max_var);
}
}  // namespace

Domain Domain::QuadraticSuperset(int64_t a, int64_t b, int64_t c,
                                 int64_t d) const {
  if (IsEmpty()) return Domain();

  if (Size() < kDomainComplexityLimit) {
    std::vector<int64_t> values;
    values.reserve(Size());
    for (const int64_t value : Values()) {
      values.push_back(  //
          CapProd(       //
              CapAdd(CapProd(a, value), b), CapAdd(CapProd(c, value), d)));
    }
    return Domain::FromValues(std::move(values));
  }

  if (a == 0) {
    return MultiplicationBy(CapProd(c, b)).AdditionWith(Domain(CapProd(d, b)));
  }
  if (c == 0) {
    return MultiplicationBy(CapProd(a, d)).AdditionWith(Domain(CapProd(d, b)));
  }

  Domain result;
  result.intervals_.reserve(NumIntervals());
  for (const auto& interval : intervals_) {
    result.intervals_.push_back(EvaluateQuadraticProdInterval(
        a, b, c, d, interval.start, interval.end));
  }
  std::sort(result.intervals_.begin(), result.intervals_.end());
  UnionOfSortedIntervals(&result.intervals_);
  return result;
}

// It is a bit difficult to see, but this code is doing the same thing as
// for all interval in this.UnionWith(implied_domain.Complement())):
//  - Take the two extreme points (min and max) in interval \inter implied.
//  - Append to result [min, max] if these points exists.
Domain Domain::SimplifyUsingImpliedDomain(const Domain& implied_domain) const {
  Domain result;
  if (implied_domain.IsEmpty()) return result;

  int i = 0;
  int64_t min_point;
  int64_t max_point;
  bool started = false;
  for (const ClosedInterval interval : intervals_) {
    // We only "close" the new result interval if it cannot be extended by
    // implied_domain.Complement(). The only extension possible look like:
    // interval_:    ...]   [....
    // implied :   ...]       [...  i  ...]
    if (started && implied_domain.intervals_[i].start < interval.start) {
      result.intervals_.push_back({min_point, max_point});
      started = false;
    }

    // Find the two extreme points in interval \inter implied_domain.
    // Always stop the loop at the first interval with and end strictly greater
    // that interval.end.
    for (; i < implied_domain.intervals_.size(); ++i) {
      const ClosedInterval current = implied_domain.intervals_[i];
      if (current.end >= interval.start && current.start <= interval.end) {
        // Current and interval have a non-empty intersection.
        const int64_t inter_max = std::min(interval.end, current.end);
        if (!started) {
          started = true;
          min_point = std::max(interval.start, current.start);
          max_point = inter_max;
        } else {
          // No need to update the min_point here, and the new inter_max must
          // necessarily be > old one.
          DCHECK_GE(inter_max, max_point);
          max_point = inter_max;
        }
      }
      if (current.end > interval.end) break;
    }
    if (i == implied_domain.intervals_.size()) break;
  }
  if (started) {
    result.intervals_.push_back({min_point, max_point});
  }
  DCHECK(IntervalsAreSortedAndNonAdjacent(result.intervals_));
  return result;
}

std::vector<int64_t> Domain::FlattenedIntervals() const {
  std::vector<int64_t> result;
  for (const ClosedInterval& interval : intervals_) {
    result.push_back(interval.start);
    result.push_back(interval.end);
  }
  return result;
}

bool Domain::operator<(const Domain& other) const {
  const auto& d1 = intervals_;
  const auto& d2 = other.intervals_;
  const int common_size = std::min(d1.size(), d2.size());
  for (int i = 0; i < common_size; ++i) {
    const ClosedInterval& i1 = d1[i];
    const ClosedInterval& i2 = d2[i];
    if (i1.start < i2.start) return true;
    if (i1.start > i2.start) return false;
    if (i1.end < i2.end) return true;
    if (i1.end > i2.end) return false;
  }
  return d1.size() < d2.size();
}

std::string Domain::ToString() const { return IntervalsAsString(intervals_); }

int64_t SumOfKMinValueInDomain(const Domain& domain, int k) {
  int64_t current_sum = 0.0;
  int current_index = 0;
  for (const ClosedInterval interval : domain) {
    if (current_index >= k) break;
    for (int v(interval.start); v <= interval.end; ++v) {
      if (current_index >= k) break;
      current_index++;
      current_sum += v;
    }
  }
  return current_sum;
}

int64_t SumOfKMaxValueInDomain(const Domain& domain, int k) {
  return -SumOfKMinValueInDomain(domain.Negation(), k);
}

SortedDisjointIntervalList::SortedDisjointIntervalList() {}

SortedDisjointIntervalList::SortedDisjointIntervalList(
    const std::vector<int64_t>& starts, const std::vector<int64_t>& ends) {
  InsertIntervals(starts, ends);
}

SortedDisjointIntervalList::SortedDisjointIntervalList(
    const std::vector<int>& starts, const std::vector<int>& ends) {
  InsertIntervals(starts, ends);
}

SortedDisjointIntervalList::SortedDisjointIntervalList(
    const std::vector<ClosedInterval>& intervals) {
  for (ClosedInterval interval : intervals) {
    InsertInterval(interval.start, interval.end);
  }
}

SortedDisjointIntervalList
SortedDisjointIntervalList::BuildComplementOnInterval(int64_t start,
                                                      int64_t end) const {
  SortedDisjointIntervalList interval_list;
  if (start > end) return interval_list;
  int64_t next_start = start;
  for (auto it = FirstIntervalGreaterOrEqual(start); it != this->end(); ++it) {
    const ClosedInterval& interval = *it;
    if (interval.start > end) break;
    if (next_start < interval.start) {
      interval_list.InsertInterval(next_start, interval.start - 1);
    }
    if (interval.end >= end) {
      return interval_list;
    }
    next_start = interval.end + 1;
  }
  if (next_start <= end) {
    interval_list.InsertInterval(next_start, end);
  }
  return interval_list;
}

SortedDisjointIntervalList::Iterator SortedDisjointIntervalList::InsertInterval(
    int64_t start, int64_t end) {
  // start > end could mean an empty interval, but we prefer to LOG(DFATAL)
  // anyway. Really, the user should never give us that.
  if (start > end) {
    LOG(DFATAL) << "Invalid interval: " << ClosedInterval({start, end});
    return intervals_.end();
  }

  auto result = intervals_.insert({start, end});
  if (!result.second) return result.first;  // Duplicate: exit immediately.

  // TODO(user): tune the algorithm below if it proves to be a bottleneck.
  // For example, one could try to avoid an insertion if it's not needed
  // (when the interval merges with a single existing interval or is fully
  // contained by one).

  // Iterate over the previous iterators whose end is after (or almost at) our
  // start. After this, "it1" will point to the first interval that needs to be
  // merged with the current interval (possibly pointing to the current interval
  // itself, if no "earlier" interval should be merged).
  auto it1 = result.first;
  if (start == kint64min) {  // Catch underflows
    it1 = intervals_.begin();
  } else {
    const int64_t before_start = start - 1;
    while (it1 != intervals_.begin()) {
      auto prev_it = it1;
      --prev_it;
      if (prev_it->end < before_start) break;
      it1 = prev_it;
    }
  }

  // Ditto, on the other side: "it2" will point to the interval *after* the last
  // one that should be merged with the current interval.
  auto it2 = result.first;
  if (end == kint64max) {
    it2 = intervals_.end();
  } else {
    const int64_t after_end = end + 1;
    do {
      ++it2;
    } while (it2 != intervals_.end() && it2->start <= after_end);
  }

  // [it1..it2) is the range (inclusive on it1, exclusive on it2) of intervals
  // that should be merged together. We'll set it3 = it2-1 and erase [it1..it3)
  // and set *it3 to the merged interval.
  auto it3 = it2;
  it3--;
  if (it1 == it3) return it3;  // Nothing was merged.
  const int64_t new_start = std::min(it1->start, start);
  const int64_t new_end = std::max(it3->end, end);
  auto it = intervals_.erase(it1, it3);
  // NOTE(user): set iterators point to *const* values. Which is expected,
  // because if one alters a set element's value, then it collapses the set
  // property! But in this very special case, we know that we can just overwrite
  // it->start, so we do it.
  const_cast<ClosedInterval*>(&(*it))->start = new_start;
  const_cast<ClosedInterval*>(&(*it))->end = new_end;
  return it;
}

template <class T>
void SortedDisjointIntervalList::InsertAll(const std::vector<T>& starts,
                                           const std::vector<T>& ends) {
  CHECK_EQ(starts.size(), ends.size());
  for (int i = 0; i < starts.size(); ++i) InsertInterval(starts[i], ends[i]);
}

void SortedDisjointIntervalList::InsertIntervals(
    const std::vector<int64_t>& starts, const std::vector<int64_t>& ends) {
  InsertAll(starts, ends);
}

void SortedDisjointIntervalList::InsertIntervals(const std::vector<int>& starts,
                                                 const std::vector<int>& ends) {
  // TODO(user): treat kint32min and kint32max as their kint64 variants.
  InsertAll(starts, ends);
}

SortedDisjointIntervalList::Iterator
SortedDisjointIntervalList::FirstIntervalGreaterOrEqual(int64_t value) const {
  const auto it = intervals_.upper_bound({value, kint64max});
  if (it == begin()) return it;
  auto it_prev = it;
  it_prev--;
  DCHECK_LE(it_prev->start, value);
  return it_prev->end >= value ? it_prev : it;
}

SortedDisjointIntervalList::Iterator
SortedDisjointIntervalList::LastIntervalLessOrEqual(int64_t value) const {
  const auto it = intervals_.upper_bound({value, kint64max});
  if (it == begin()) return end();
  auto it_prev = it;
  it_prev--;
  return it_prev;
}

std::string SortedDisjointIntervalList::DebugString() const {
  std::string str;
  for (const ClosedInterval& interval : intervals_) {
    str += interval.DebugString();
  }
  return str;
}

}  // namespace operations_research
