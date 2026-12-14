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

#include "ortools/base/accurate_sum.h"

#include <cmath>
#include <cstdint>
#include <limits>
#include <sstream>
#include <vector>

#include "gtest/gtest.h"

namespace operations_research {
namespace {

// A 6-significant-digit decimal floating-point type matching the worked example
// in https://en.wikipedia.org/wiki/Kahan_summation_algorithm#Worked_example.
class Decimal6Float {
 public:
  Decimal6Float() : value_(0.0) {}
  explicit Decimal6Float(double value) : value_(RoundTo6SigFigs(value)) {}

  double value() const { return value_; }

  Decimal6Float operator+(const Decimal6Float& other) const {
    return Decimal6Float(value_ + other.value_);
  }

  Decimal6Float operator-(const Decimal6Float& other) const {
    return Decimal6Float(value_ - other.value_);
  }

  Decimal6Float& operator+=(const Decimal6Float& other) {
    *this = *this + other;
    return *this;
  }

  bool operator>=(const Decimal6Float& other) const {
    return value_ >= other.value_;
  }

  [[maybe_unused]] friend Decimal6Float fabs(const Decimal6Float x) {
    return Decimal6Float(std::fabs(x.value_));
  }

  [[maybe_unused]] friend bool isfinite(const Decimal6Float x) {
    return std::isfinite(x.value_);
  }

 private:
  static double RoundTo6SigFigs(double x) {
    if (x == 0.0) return 0.0;
    const double scale =
        std::pow(10.0, 5 - std::floor(std::log10(std::abs(x))));
    return std::round(x * scale) / scale;
  }

  double value_;
};

TEST(AccurateSumTest, DefaultValueIsZero) {
  AccurateSum<double> sum;
  EXPECT_EQ(sum.Value(), 0.0);
}

TEST(AccurateSumTest, WikipediaWorkedExample) {
  const Decimal6Float a(10000.0);
  const Decimal6Float b(3.14159);
  const Decimal6Float c(2.71828);

  // Naive 6-digit summation rounds 10000.0 + 3.14159 to 10003.1 and then
  // 10003.1 + 2.71828 to 10005.8 instead of the true rounded sum 10005.9.
  const Decimal6Float naive_sum = (a + b) + c;
  EXPECT_NEAR(naive_sum.value(), 10005.8, 1e-9);

  AccurateSum<Decimal6Float> kahan_sum;
  kahan_sum.Add(a);
  kahan_sum.Add(b);
  kahan_sum.Add(c);
  EXPECT_NEAR(kahan_sum.Value().value(), 10005.9, 1e-9);
}

TEST(AccurateSumTest, SubUlpAdditionsCarryIntoSum) {
  // In IEEE-754 double precision, 1.0 + 1e-16 == 1.0 (since ulp(1.0) = 2^-52
  // ~= 2.22e-16). Adding 1e-16 ten times in naive arithmetic leaves the sum at
  // 1.0, whereas Kahan summation accumulates the sub-ulp increments in the
  // compensation term and carries them into the high-order sum.
  constexpr double kSubUlp = 1e-16;
  ASSERT_EQ(1.0 + kSubUlp, 1.0);

  double naive_sum = 1.0;
  AccurateSum<double> kahan_sum;
  kahan_sum.Add(1.0);
  for (int i = 0; i < 10; ++i) {
    naive_sum += kSubUlp;
    kahan_sum.Add(kSubUlp);
  }
  EXPECT_EQ(naive_sum, 1.0);
  EXPECT_GT(kahan_sum.Value(), 1.0);
  EXPECT_EQ(kahan_sum.Value(), 1.0 + 1e-15);
}

TEST(AccurateSumTest, SmallIncrementsAreAccumulated) {
  constexpr double kEpsilon = 1e-16;
  ASSERT_EQ(1.0 + kEpsilon, 1.0);

  constexpr int kNumAdds = 10'000'000;
  double naive_sum = 1.0;
  AccurateSum<double> kahan_sum;
  kahan_sum.Add(1.0);
  for (int i = 0; i < kNumAdds; ++i) {
    naive_sum += kEpsilon;
    kahan_sum.Add(kEpsilon);
  }
  EXPECT_EQ(naive_sum, 1.0);
  EXPECT_EQ(kahan_sum.Value(), 1.0 + 1e-9);
}

TEST(AccurateSumTest, SumOfSquares) {
  for (const bool increasing : {true, false}) {
    AccurateSum<double> kahan_sum;
    double naive_sum = 0.0;
    constexpr int64_t kN = 1'000'000;
    for (int64_t i = 0; i <= kN; ++i) {
      const int64_t v = increasing ? i : kN - i;
      const double sq = static_cast<double>(v * v);
      kahan_sum.Add(sq);
      naive_sum += sq;
    }
    const double expected_sum =
        static_cast<double>((kN * (kN + 1) * (2 * kN + 1)) / 6);
    EXPECT_EQ(kahan_sum.Value(), expected_sum);
    EXPECT_NE(naive_sum, expected_sum);
  }
}

TEST(AccurateSumTest, CopyPreservesCompensation) {
  constexpr double kSubHalfUlp = 1e-16;
  ASSERT_EQ(1.0 + kSubHalfUlp, 1.0);

  AccurateSum<double> sum;
  sum.Add(1.0);
  sum.Add(kSubHalfUlp);
  // After one sub-half-ulp addition, Value() is still 1.0 and kSubHalfUlp is
  // held only in error_sum_.
  EXPECT_EQ(sum.Value(), 1.0);

  AccurateSum<double> copy = sum;
  copy.Add(kSubHalfUlp);
  // Because error_sum_ was preserved in `copy`, the second kSubHalfUlp pushes
  // the total compensation to 2e-16 > 0.5 * ulp(1.0), rounding Value() up.
  EXPECT_GT(copy.Value(), 1.0);
}

TEST(NeumaierSumTest, DefaultValueIsZero) {
  const NeumaierSum<double> sum;
  EXPECT_EQ(sum.Value(), 0.0);
  EXPECT_EQ(sum.ValueWithout(0.0), 0.0);
}

TEST(NeumaierSumTest, WikipediaWorkedExample) {
  const Decimal6Float a(10000.0);
  const Decimal6Float b(3.14159);
  const Decimal6Float c(2.71828);

  const Decimal6Float naive_sum = (a + b) + c;
  EXPECT_NEAR(naive_sum.value(), 10005.8, 1e-9);

  NeumaierSum<Decimal6Float> neumaier_sum;
  neumaier_sum.Add(a);
  neumaier_sum.Add(b);
  neumaier_sum.Add(c);
  EXPECT_NEAR(neumaier_sum.Value().value(), 10005.9, 1e-9);
}

TEST(NeumaierSumTest, SubUlpAdditionsCarryIntoSum) {
  constexpr double kSubUlp = 1e-16;
  ASSERT_EQ(1.0 + kSubUlp, 1.0);

  double naive_sum = 1.0;
  NeumaierSum<double> neumaier_sum;
  neumaier_sum.Add(1.0);
  for (int i = 0; i < 10; ++i) {
    naive_sum += kSubUlp;
    neumaier_sum.Add(kSubUlp);
  }
  EXPECT_EQ(naive_sum, 1.0);
  EXPECT_GT(neumaier_sum.Value(), 1.0);
  EXPECT_EQ(neumaier_sum.Value(), 1.0 + 1e-15);
}

TEST(NeumaierSumTest, SmallIncrementsAreAccumulated) {
  constexpr double kEpsilon = 1e-16;
  ASSERT_EQ(1.0 + kEpsilon, 1.0);

  constexpr int kNumAdds = 10'000'000;
  double naive_sum = 1.0;
  NeumaierSum<double> neumaier_sum;
  neumaier_sum.Add(1.0);
  for (int i = 0; i < kNumAdds; ++i) {
    naive_sum += kEpsilon;
    neumaier_sum.Add(kEpsilon);
  }
  EXPECT_EQ(naive_sum, 1.0);
  EXPECT_EQ(neumaier_sum.Value(), 1.0 + 1e-9);
}

TEST(NeumaierSumTest, SumOfSquares) {
  for (const bool increasing : {true, false}) {
    NeumaierSum<double> neumaier_sum;
    double naive_sum = 0.0;
    constexpr int64_t kN = 1'000'000;
    for (int64_t i = 0; i <= kN; ++i) {
      const int64_t v = increasing ? i : kN - i;
      const double sq = static_cast<double>(v * v);
      neumaier_sum.Add(sq);
      naive_sum += sq;
    }
    const double expected_sum =
        static_cast<double>((kN * (kN + 1) * (2 * kN + 1)) / 6);
    EXPECT_EQ(neumaier_sum.Value(), expected_sum);
    EXPECT_NE(naive_sum, expected_sum);
  }
}

TEST(NeumaierSumTest, CopyPreservesCompensation) {
  constexpr double kSubHalfUlp = 1e-16;
  ASSERT_EQ(1.0 + kSubHalfUlp, 1.0);

  NeumaierSum<double> sum;
  sum.Add(1.0);
  sum.Add(kSubHalfUlp);
  EXPECT_EQ(sum.Value(), 1.0);

  NeumaierSum<double> copy = sum;
  copy.Add(kSubHalfUlp);
  EXPECT_GT(copy.Value(), 1.0);
}

TEST(NeumaierSumTest, LargeTermAfterSmallTermCompensation) {
  NeumaierSum<double> neumaier_sum;
  neumaier_sum.Add(1.0);
  neumaier_sum.Add(1e100);
  neumaier_sum.Add(1.0);
  neumaier_sum.Add(-1e100);
  EXPECT_EQ(neumaier_sum.Value(), 2.0);
  EXPECT_EQ(neumaier_sum.ValueWithout(1.0), 1.0);
}

TEST(NeumaierSumTest, AvoidsKahan16384RoundingCorruption) {
  const double big_m_1 = 1e20;
  const double big_m_2 = std::ldexp(1.0, 66);
  const double moderate_terms[] = {10000.0, -3500.5, 250.25,
                                   -12.125, 0.375,   1.0};
  const double stream[] = {
      moderate_terms[0], big_m_1,          moderate_terms[1], -big_m_1,
      moderate_terms[2], big_m_2,          moderate_terms[3], moderate_terms[4],
      -big_m_2,          moderate_terms[5]};

  double kahan_sum = 0.0;
  double kahan_c = 0.0;
  for (const double x : stream) {
    const double y = x - kahan_c;
    const double t = kahan_sum + y;
    kahan_c = (t - kahan_sum) - y;
    kahan_sum = t;
  }
  EXPECT_EQ(kahan_sum, 16385.0);

  NeumaierSum<double> sum;
  for (const double x : stream) {
    sum.Add(x);
  }
  const double expected_total =
      10000.0 - 3500.5 + 250.25 - 12.125 + 0.375 + 1.0;
  EXPECT_EQ(sum.Value(), expected_total);
  for (const double term : moderate_terms) {
    EXPECT_EQ(sum.ValueWithout(term), expected_total - term);
  }
}

TEST(NeumaierSumTest, OverflowDoesNotProduceNaN) {
  constexpr double kMax = std::numeric_limits<double>::max();
  NeumaierSum<double> pos_overflow;
  pos_overflow.Add(kMax);
  pos_overflow.Add(kMax);
  EXPECT_EQ(pos_overflow.Value(), std::numeric_limits<double>::infinity());
  EXPECT_EQ(pos_overflow.ValueWithout(kMax),
            std::numeric_limits<double>::infinity());

  NeumaierSum<double> neg_overflow;
  neg_overflow.Add(-kMax);
  neg_overflow.Add(-kMax);
  EXPECT_EQ(neg_overflow.Value(), -std::numeric_limits<double>::infinity());
  EXPECT_EQ(neg_overflow.ValueWithout(-kMax),
            -std::numeric_limits<double>::infinity());
}

TEST(NeumaierSumTest, ValueWithoutCompensatesLargeUncancelledTerm) {
  const double big = std::ldexp(1.0, 66) + 16384.0;
  NeumaierSum<double> s;
  s.Add(big);
  s.Add(8100.0);
  s.Add(8100.0);
  ASSERT_EQ(s.Value(), big + 16384.0);
  EXPECT_EQ(s.ValueWithout(8100.0), big);

  NeumaierSum<double> small_then_large;
  small_then_large.Add(10000.0);
  EXPECT_EQ(small_then_large.ValueWithout(1e20), 10000.0 - 1e20);

  constexpr double kMax = std::numeric_limits<double>::max();
  NeumaierSum<double> near_max;
  near_max.Add(kMax);
  EXPECT_EQ(near_max.ValueWithout(-kMax),
            std::numeric_limits<double>::infinity());
}

TEST(NeumaierSumTest, SelfAdditionIsSafe) {
  NeumaierSum<double> s;
  s.Add(1.0);
  s.Add(1e-16);
  s.Add(s);
  EXPECT_EQ(s.Value(), 2.0 + 2e-16);
}

TEST(NeumaierSumTest, AddNeumaierSumAndContainerAndComputeNeumaierSum) {
  const std::vector<double> values = {1.0, 1e100, 1.0, -1e100};
  NeumaierSum<double> first;
  first.AddContainer(values);
  EXPECT_EQ(first.Value(), 2.0);
  EXPECT_EQ(ComputeNeumaierSum<double>(values), 2.0);

  NeumaierSum<double> second;
  second.Add(0.5);
  second.Add(first);
  EXPECT_EQ(second.Value(), 2.5);
}

TEST(NeumaierSumTest, StreamOutput) {
  NeumaierSum<double> s;
  s.Add(1.0);
  s.Add(1e-16);
  std::ostringstream oss;
  oss << s;
  EXPECT_EQ(oss.str(), "(Value=1, CompensatingTerm=1e-16)");
}

TEST(NeumaierSumTest, NonFiniteInputsAndInfCancellation) {
  constexpr double kInf = std::numeric_limits<double>::infinity();
  constexpr double kNan = std::numeric_limits<double>::quiet_NaN();

  NeumaierSum<double> inf_cancel;
  inf_cancel.Add(1.0);
  inf_cancel.Add(kInf);
  EXPECT_EQ(inf_cancel.Value(), kInf);
  inf_cancel.Add(-kInf);
  EXPECT_TRUE(std::isnan(inf_cancel.Value()));

  NeumaierSum<double> nan_sum;
  nan_sum.Add(1.0);
  nan_sum.Add(kNan);
  EXPECT_TRUE(std::isnan(nan_sum.Value()));
  EXPECT_TRUE(std::isnan(nan_sum.ValueWithout(1.0)));
}

}  // namespace
}  // namespace operations_research
