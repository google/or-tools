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

#ifndef ORTOOLS_BASE_ACCURATE_SUM_H_
#define ORTOOLS_BASE_ACCURATE_SUM_H_

#include <cmath>
#include <ostream>

#include "absl/types/span.h"

namespace operations_research {

// Kahan summation compensation algorithm.
//
//   http://en.wikipedia.org/wiki/Kahan_summation_algorithm
template <typename FpNumber>
class AccurateSum {
 public:
  // You may copy-construct an AccurateSum.
  AccurateSum() : sum_(), error_sum_() {}

  // Adds an FpNumber to the sum.
  void Add(const FpNumber& value) {
    error_sum_ += value;
    const FpNumber new_sum = sum_ + error_sum_;
    error_sum_ += sum_ - new_sum;
    sum_ = new_sum;
  }

  // Gets the value of the sum.
  FpNumber Value() const { return sum_; }

 private:
  FpNumber sum_;
  FpNumber error_sum_;
};

// Compensated summation using the Kahan-Babuska-Neumaier algorithm:
// - I. Babuska, "Numerical stability in mathematical analysis," in Information
//   Processing 68 (Proceedings of IFIP Congress 1968), Vol. 1, pp. 11-23,
//   North-Holland, Amsterdam, 1969.
// - A. Neumaier, "Rundungsfehleranalyse einiger Verfahren zur Summation
//   endlicher Summen," Zeitschrift fuer Angewandte Mathematik und Mechanik
//   (ZAMM), 54(1):39-51, 1974, https://doi.org/10.1002/zamm.19740540106
//
// Advantages of Neumaier's algorithm ("improved Kahan-Babuska algorithm") over
// Kahan and Babuska summation:
// 1. Order-independent exact single-step error recovery:
//    Classical Kahan summation updates `new_sum = sum_ + value` and recovers
//    the rounding error via `error_sum_ += (sum_ - new_sum) + value`. By
//    Dekker's `FastTwoSum` theorem (1971), `(sum_ - new_sum) + value` equals
//    the exact rounding error `(sum_ + value) - new_sum` only when
//    `|sum_| >= |value|`. When a new term has larger magnitude than the running
//    sum (`|value| > |sum_|`), `sum_ - new_sum` truncates the low-order bits of
//    `sum_`, losing precision instead of recovering it (for example, summing
//    `[1e4, 1e20, -1e20]` in binary64 where `ulp(1e20) = 16384` yields `16384`
//    with Kahan summation instead of `1e4`). Neumaier (1974) branches on
//    `fabs(sum_) >= fabs(value)` and swaps the operands in the `FastTwoSum`
//    error recovery (`(value - new_sum) + sum_` when `|sum_| < |value|`),
//    recovering the exact single-step rounding error regardless of summand
//    ordering and bounding the total backward error by
//    `(2*u + O(n*u^2)) * sum_i |x_i|` (where `u` is unit roundoff).
// 2. Lower arithmetic cost than branchless `TwoSum`:
//    `NeumaierSum::Add` requires 1 magnitude comparison and 4 floating-point
//    additions per term, compared to 6 serial floating-point additions in
//    Knuth's branchless `TwoSum`.
//
// Requirements and non-finite behavior:
// Any default-constructible floating-point-like type supporting `+`, `-`, `+=`,
// `>=`, and ADL-findable `fabs()` and `isfinite()` can be used (worthless on
// integers). Like `AccurateSum`, `NeumaierSum` does not prevent overflow, but
// unlike `AccurateSum` it guards `!isfinite(new_sum)` and resets `error_sum_`
// so injecting a single infinity preserves `+/-infinity` (summing opposite
// infinities still yields `NaN`).
template <typename FpNumber>
class NeumaierSum {
 public:
  NeumaierSum() = default;

  // Adds `value` to the compensated running sum. Unlike Kahan summation
  // (`AccurateSum::Add()`), `Add()` accumulates rounding errors into
  // `error_sum_` without folding them back into `sum_`, so `Value()` returns
  // `sum_ + error_sum_`.
  void Add(const FpNumber& value) {
    using std::fabs;      // NOLINT(misc-include-cleaner) - ADL
    using std::isfinite;  // NOLINT(misc-include-cleaner) - ADL
    const FpNumber new_sum = sum_ + value;
    if (!isfinite(new_sum)) {
      sum_ = new_sum;
      error_sum_ = FpNumber();
      return;
    }
    if (fabs(sum_) >= fabs(value)) {
      error_sum_ += (sum_ - new_sum) + value;
    } else {
      error_sum_ += (value - new_sum) + sum_;
    }
    sum_ = new_sum;
  }

  // Adds `that` NeumaierSum to the sum.
  void Add(const NeumaierSum& that) {
    // Copy before `Add(that.sum_)` so self-addition (`s.Add(s)`) is safe.
    const FpNumber error_sum = that.error_sum_;
    Add(that.sum_);
    Add(error_sum);
  }

  // Adds all elements of container `c` to the sum.
  template <class C>
  void AddContainer(const C& c) {
    for (const auto& value : c) Add(value);
  }

  // Gets the compensated sum `sum_ + error_sum_`.
  FpNumber Value() const { return sum_ + error_sum_; }

  // Gets the compensated sum after subtracting finite `x` from the running sum.
  FpNumber ValueWithout(const FpNumber& x) const {
    using std::fabs;      // NOLINT(misc-include-cleaner) - ADL
    using std::isfinite;  // NOLINT(misc-include-cleaner) - ADL
    if (!isfinite(sum_)) return sum_;
    const FpNumber new_sum = sum_ - x;
    if (!isfinite(new_sum)) return new_sum;
    const FpNumber comp =
        fabs(sum_) >= fabs(x) ? (sum_ - new_sum) - x : sum_ - (new_sum + x);
    return new_sum + (error_sum_ + comp);
  }

  friend std::ostream& operator<<(std::ostream& os, const NeumaierSum& sum) {
    return os << "(Value=" << sum.Value()
              << ", CompensatingTerm=" << sum.error_sum_ << ")";
  }

 private:
  FpNumber sum_{};
  FpNumber error_sum_{};
};

// Helper function to compute a Neumaier compensated sum over `values`.
template <typename FpNumber>
FpNumber ComputeNeumaierSum(absl::Span<const FpNumber> values) {
  NeumaierSum<FpNumber> sum;
  sum.AddContainer(values);
  return sum.Value();
}

}  // namespace operations_research

#endif  // ORTOOLS_BASE_ACCURATE_SUM_H_
