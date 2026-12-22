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

#include "ortools/sat/ls/chain_timing.h"

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

#include "absl/log/check.h"

namespace operations_research {
namespace sat {
namespace ls {

int64_t ConvexPwl::Value(int64_t x) const {
  DCHECK_GE(x, lo);
  DCHECK_LE(x, hi);
  int64_t value = value_at_lo;
  for (size_t i = 0; i < slopes.size(); ++i) {
    const int64_t start = slopes[i].first;
    if (start >= x) break;
    const int64_t end =
        i + 1 < slopes.size() ? std::min(x, slopes[i + 1].first) : x;
    value += slopes[i].second * (end - start);
  }
  return value;
}

int64_t ConvexPwl::LeftmostArgMinUpTo(int64_t bound) const {
  DCHECK_LE(lo, bound);
  const int64_t b = std::min(hi, bound);
  for (const auto& [x, slope] : slopes) {
    if (x > b) break;
    if (slope >= 0) return x;
  }
  return b;
}

namespace {

// Adds `delta` to the slope of `f` on [x, hi].
void AddSlopeFrom(int64_t x, int64_t delta, ConvexPwl* f) {
  if (delta == 0 || x > f->hi) return;
  x = std::max(x, f->lo);
  auto& s = f->slopes;
  // First segment starting at or after x.
  auto it = std::lower_bound(s.begin(), s.end(), x,
                             [](const std::pair<int64_t, int64_t>& seg,
                                int64_t v) { return seg.first < v; });
  if (it == s.end() || it->first != x) {
    // Split the segment containing x (there is one since x >= lo == s[0]).
    DCHECK(it != s.begin());
    it = s.insert(it, {x, std::prev(it)->second});
  }
  for (; it != s.end(); ++it) it->second += delta;
}

// Restricts the domain of `f` to [lb, ub] (may make it empty).
void Restrict(int64_t lb, int64_t ub, ConvexPwl* f) {
  if (lb > f->lo && lb <= f->hi) {
    f->value_at_lo = f->Value(lb);
    auto& s = f->slopes;
    size_t first = 0;
    while (first + 1 < s.size() && s[first + 1].first <= lb) ++first;
    s.erase(s.begin(), s.begin() + first);
    s[0].first = lb;
    f->lo = lb;
  } else if (lb > f->hi) {
    f->lo = lb;
  }
  f->hi = std::min(f->hi, ub);
  if (f->empty()) return;
  while (f->slopes.size() > 1 && f->slopes.back().first > f->hi) {
    f->slopes.pop_back();
  }
}

// Replaces f by t -> min_{s <= t - gap} f(s), on [lo + gap, unbounded).
void PrefixMinAndShift(int64_t gap, ConvexPwl* f) {
  auto& s = f->slopes;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i].second >= 0) {
      s.resize(i + 1);
      s[i].second = 0;
      break;
    }
  }
  // A still-decreasing last segment up to a finite hi becomes flat after hi.
  if (s.back().second < 0 && f->hi < kUnboundedTime) {
    s.push_back({f->hi, 0});
  }
  f->hi = kUnboundedTime;
  f->lo += gap;
  for (auto& seg : s) seg.first += gap;
}

void AddVisitCost(const ChainTiming::Visit& v, ConvexPwl* f) {
  AddSlopeFrom(f->lo, v.linear_cost, f);
  f->value_at_lo += v.linear_cost * f->lo;
  if (v.tardiness_weight > 0) {
    AddSlopeFrom(v.tardiness_due, v.tardiness_weight, f);
    f->value_at_lo +=
        v.tardiness_weight * std::max<int64_t>(0, f->lo - v.tardiness_due);
  }
  if (v.earliness_weight > 0) {
    AddSlopeFrom(f->lo, -v.earliness_weight, f);
    AddSlopeFrom(v.earliness_due, v.earliness_weight, f);
    f->value_at_lo +=
        v.earliness_weight * std::max<int64_t>(0, v.earliness_due - f->lo);
  }
}

}  // namespace

bool ChainTiming::Solve(const std::vector<Visit>& visits,
                        const std::vector<int64_t>& gaps,
                        std::vector<int64_t>* times, int64_t* cost) {
  const int n = static_cast<int>(visits.size());
  DCHECK_EQ(gaps.size() + 1, std::max<size_t>(1, visits.size()));
  times->clear();
  *cost = 0;
  if (n == 0) return true;
  forward_.resize(n);
  for (int k = 0; k < n; ++k) {
    ConvexPwl& f = forward_[k];
    if (k == 0) {
      f.lo = visits[0].lb;
      f.hi = visits[0].ub;
      f.value_at_lo = 0;
      f.slopes.assign(1, {f.lo, 0});
      if (f.empty()) return false;
    } else {
      f = forward_[k - 1];
      PrefixMinAndShift(gaps[k - 1], &f);
      Restrict(visits[k].lb, visits[k].ub, &f);
      if (f.empty()) return false;
    }
    AddVisitCost(visits[k], &f);
  }
  // An objective still decreasing at an unbounded horizon is unbounded.
  const ConvexPwl& last = forward_[n - 1];
  if (last.hi >= kUnboundedTime && last.slopes.back().second < 0) return false;
  times->resize(n);
  (*times)[n - 1] = last.LeftmostArgMinUpTo(last.hi);
  *cost = last.Value((*times)[n - 1]);
  for (int k = n - 2; k >= 0; --k) {
    (*times)[k] = forward_[k].LeftmostArgMinUpTo((*times)[k + 1] - gaps[k]);
  }
  return true;
}

}  // namespace ls
}  // namespace sat
}  // namespace operations_research
