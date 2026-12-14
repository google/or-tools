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

#include "ortools/util/fp_utils.h"

#include <algorithm>
#include <bit>
#include <cfenv>  // NOLINT(build/c++11)
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numeric>
#include <random>
#include <vector>

#include "absl/log/check.h"
#include "absl/random/distributions.h"
#include "absl/random/random.h"
#include "absl/types/span.h"
#include "gtest/gtest.h"
#include "ortools/base/gmock.h"
#include "ortools/base/types.h"
#include "ortools/util/fp_utils_testing.h"
#include "ortools/util/full_precision_inequalities.h"

namespace operations_research {
namespace {

using ::testing::Not;
using ::testing::Pointwise;

// To have more readable one-liners below.
const double kInfinity = std::numeric_limits<double>::infinity();

// Use volatile to prevent the compiler from optimizing away the code.
// See for example https://cppreference.com/cpp/numeric/fenv/fetestexcept
volatile double kZero = 0.0;

double GenerateNaN() { return kZero / kZero; }

double GenerateDivisionByZero() { return 1.0 / kZero; }

void RunFloatingPointExceptionTest(const int exception_flags) {
  ScopedFloatingPointEnv scoped_fenv(exception_flags);
  if (!scoped_fenv.exceptions_enabled()) {
    GTEST_SKIP() << "Floating point exceptions are not supported.";
  }
  if (exception_flags & FE_INVALID) {
    EXPECT_DEATH(
        {
          const double x = GenerateNaN();
          EXPECT_NE(x, x);  // Use the value to prevent removal by optimization.
        },
        "");
  } else {
    const double x = GenerateNaN();
    EXPECT_NE(x, x);
  }
  if (exception_flags & FE_DIVBYZERO) {
    EXPECT_DEATH(
        {
          // Use the value to prevent removal by optimization.
          EXPECT_EQ(kInfinity, GenerateDivisionByZero());
        },
        "");
  } else {
    EXPECT_EQ(kInfinity, GenerateDivisionByZero());
  }
}

TEST(ScopedFpEnv, NoDetection) { RunFloatingPointExceptionTest(0); }

TEST(ScopedFpEnv, NanDetection) { RunFloatingPointExceptionTest(FE_INVALID); }

TEST(ScopedFpEnv, DivisionByZeroDetection) {
  RunFloatingPointExceptionTest(FE_DIVBYZERO);
}

TEST(ScopedFpEnv, NanDetectionDivisionByZeroDetection) {
  RunFloatingPointExceptionTest(FE_INVALID | FE_DIVBYZERO);
}

TEST(ScopedFpEnv, RestoresDefaultMaskAfterScope) {
  {
    ScopedFloatingPointEnv scoped_fenv(FE_DIVBYZERO);
    if (!scoped_fenv.exceptions_enabled()) {
      GTEST_SKIP() << "Floating point exceptions are not supported.";
    }
  }
  EXPECT_EQ(kInfinity, GenerateDivisionByZero());
}

TEST(ScopedFpEnv, RestoresPreviousMaskAfterNestedScope) {
  ScopedFloatingPointEnv outer_fenv(FE_INVALID);
  if (!outer_fenv.exceptions_enabled()) {
    GTEST_SKIP() << "Floating point exceptions are not supported.";
  }
  {
    ScopedFloatingPointEnv inner_fenv(FE_DIVBYZERO);
    ASSERT_TRUE(inner_fenv.exceptions_enabled());
  }
  // Division by zero should no longer trap after inner_fenv is destroyed.
  EXPECT_EQ(kInfinity, GenerateDivisionByZero());
  // NaN generation should still trap because outer_fenv is still active.
  EXPECT_DEATH(
      {
        const double x = GenerateNaN();
        EXPECT_NE(x, x);
      },
      "");
}

TEST(WithinAbsoluteOrRelativeTolerancesTest, ExpectedValue) {
  EXPECT_THAT(-kInfinity,
              WithinAbsoluteOrRelativeTolerances(-kInfinity, 1e-6, 1e-6));
  EXPECT_THAT(kInfinity,
              WithinAbsoluteOrRelativeTolerances(kInfinity, 1e-6, 1e-6));
  EXPECT_THAT(kInfinity,
              Not(WithinAbsoluteOrRelativeTolerances(-kInfinity, 1e-6, 1e-6)));
  EXPECT_THAT(-kInfinity,
              Not(WithinAbsoluteOrRelativeTolerances(kInfinity, 1e-6, 1e-6)));
  EXPECT_THAT(kInfinity,
              Not(WithinAbsoluteOrRelativeTolerances(1.0, 1e-6, 1e-6)));
  EXPECT_THAT(1.0,
              Not(WithinAbsoluteOrRelativeTolerances(-kInfinity, 1e-6, 1e-6)));
  EXPECT_THAT(1.0 + 1e-7, WithinAbsoluteOrRelativeTolerances(1.0, 1e-6, 1e-6));
  EXPECT_THAT(1.0 + 1e-5,
              Not(WithinAbsoluteOrRelativeTolerances(1.0, 1e-6, 1e-6)));
  EXPECT_THAT(0.0 + 1e-7, WithinAbsoluteOrRelativeTolerances(0.0, 1e-6, 1e-6));
  EXPECT_THAT(0.0 + 1e-5,
              Not(WithinAbsoluteOrRelativeTolerances(0.0, 1e-6, 1e-6)));
  EXPECT_THAT(std::numeric_limits<double>::quiet_NaN(),
              Not(WithinAbsoluteOrRelativeTolerances(1.0, 1e-6, 1e-6)));
  // Test that we use the relative tolerance for big numbers.
  EXPECT_THAT(100.0 + 1e-5,
              WithinAbsoluteOrRelativeTolerances(100.0, 1e-6, 1e-10));
  EXPECT_THAT(100.0 + 1e-3,
              Not(WithinAbsoluteOrRelativeTolerances(100.0, 1e-6, 1e-10)));
  // Test that we use the absolute tolerance for comparison with zero.
  EXPECT_THAT(1e-11, WithinAbsoluteOrRelativeTolerances(0.0, 1e-6, 1e-10));
  EXPECT_THAT(1e-9, Not(WithinAbsoluteOrRelativeTolerances(0.0, 1e-6, 1e-10)));
}

TEST(WithinAbsoluteOrRelativeTolerancesTest, Vectors) {
  EXPECT_THAT(std::vector<double>({100.0 + 1e-5}),
              Pointwise(WithinAbsoluteOrRelativeTolerances(1e-6, 1e-10),
                        std::vector<double>({100.0})));
  EXPECT_THAT(std::vector<double>({100.0 + 1e-3}),
              Pointwise(Not(WithinAbsoluteOrRelativeTolerances(1e-6, 1e-10)),
                        std::vector<double>({100.0})));
}

TEST(Comparable, WithinSameAbsoluteOrRelativeTolerance) {
  EXPECT_THAT(-kInfinity,
              WithinSameAbsoluteOrRelativeTolerance(-kInfinity, 1e-6));
  EXPECT_THAT(kInfinity,
              WithinSameAbsoluteOrRelativeTolerance(kInfinity, 1e-6));
  EXPECT_THAT(kInfinity,
              Not(WithinSameAbsoluteOrRelativeTolerance(-kInfinity, 1e-6)));
  EXPECT_THAT(-kInfinity,
              Not(WithinSameAbsoluteOrRelativeTolerance(kInfinity, 1e-6)));
  EXPECT_THAT(kInfinity, Not(WithinSameAbsoluteOrRelativeTolerance(1.0, 1e-6)));
  EXPECT_THAT(1.0,
              Not(WithinSameAbsoluteOrRelativeTolerance(-kInfinity, 1e-6)));
  EXPECT_THAT(1.0 + 1e-7, WithinSameAbsoluteOrRelativeTolerance(1.0, 1e-6));
  EXPECT_THAT(1.0 + 1e-5,
              Not(WithinSameAbsoluteOrRelativeTolerance(1.0, 1e-6)));
  EXPECT_THAT(0.0 + 1e-7, WithinSameAbsoluteOrRelativeTolerance(0.0, 1e-6));
  EXPECT_THAT(0.0 + 1e-5,
              Not(WithinSameAbsoluteOrRelativeTolerance(0.0, 1e-6)));
  EXPECT_THAT(std::numeric_limits<double>::quiet_NaN(),
              Not(WithinSameAbsoluteOrRelativeTolerance(1.0, 1e-6)));
  // Test that we use the relative tolerance for big numbers.
  EXPECT_THAT(100.0 + 1e-5, WithinSameAbsoluteOrRelativeTolerance(100.0, 1e-6));
  EXPECT_THAT(100.0 + 1e-3,
              Not(WithinSameAbsoluteOrRelativeTolerance(100.0, 1e-6)));
  // Test that we use the absolute tolerance for comparison with zero.
  EXPECT_THAT(1e-7, WithinSameAbsoluteOrRelativeTolerance(0.0, 1e-6));
  EXPECT_THAT(1e-5, Not(WithinSameAbsoluteOrRelativeTolerance(0.0, 1e-6)));
}

TEST(WithinSameAbsoluteOrRelativeToleranceTest, Vectors) {
  EXPECT_THAT(std::vector<double>({100.0 + 1e-5}),
              Pointwise(WithinSameAbsoluteOrRelativeTolerance(1e-6),
                        std::vector<double>({100.0})));
  EXPECT_THAT(std::vector<double>({100.0 + 1e-3}),
              Pointwise(Not(WithinSameAbsoluteOrRelativeTolerance(1e-6)),
                        std::vector<double>({100.0})));
}

TEST(Comparable, ComparisonsWithinAbolusteTolerance) {
  EXPECT_TRUE(AreWithinAbsoluteTolerance(-kInfinity, -kInfinity, 1e-6));
  EXPECT_TRUE(AreWithinAbsoluteTolerance(kInfinity, kInfinity, 1e-6));
  EXPECT_FALSE(AreWithinAbsoluteTolerance(-kInfinity, kInfinity, 1e-6));
  EXPECT_FALSE(AreWithinAbsoluteTolerance(kInfinity, -kInfinity, 1e-6));
  EXPECT_FALSE(AreWithinAbsoluteTolerance(1.0, kInfinity, 1e-6));
  EXPECT_FALSE(AreWithinAbsoluteTolerance(-kInfinity, 1.0, 1e-6));
  EXPECT_TRUE(AreWithinAbsoluteTolerance(1.0, 1.0 + 1e-7, 1e-6));
  EXPECT_FALSE(AreWithinAbsoluteTolerance(1.0, 1.0 + 1e-5, 1e-6));
  EXPECT_TRUE(AreWithinAbsoluteTolerance(0.0, 0.0 + 1e-7, 1e-6));
  EXPECT_FALSE(AreWithinAbsoluteTolerance(0.0, 0.0 + 1e-5, 1e-6));
  EXPECT_FALSE(AreWithinAbsoluteTolerance(
      1.0, std::numeric_limits<double>::quiet_NaN(), 1e-6));
}

TEST(IsSmallerWithinToleranceTest, BasicTest) {
  EXPECT_TRUE(IsSmallerWithinTolerance(kInfinity, kInfinity, 1e-6));
  EXPECT_TRUE(IsSmallerWithinTolerance(-kInfinity, -kInfinity, 1e-6));
  EXPECT_TRUE(IsSmallerWithinTolerance(-kInfinity, kInfinity, 1e-6));
  EXPECT_FALSE(IsSmallerWithinTolerance(kInfinity, -kInfinity, 1e-6));

  EXPECT_TRUE(IsSmallerWithinTolerance(123.456, kInfinity, 1e-6));
  EXPECT_FALSE(IsSmallerWithinTolerance(kInfinity, 4567.0, 1e-6));

  const double kNaN = std::numeric_limits<double>::quiet_NaN();
  EXPECT_FALSE(IsSmallerWithinTolerance(kNaN, kNaN, 1e-6));
  EXPECT_FALSE(IsSmallerWithinTolerance(kNaN, kInfinity, 1e-6));
  EXPECT_FALSE(IsSmallerWithinTolerance(kNaN, -kInfinity, 1e-6));
  EXPECT_FALSE(IsSmallerWithinTolerance(kNaN, 0.0, 1e-6));
  EXPECT_FALSE(IsSmallerWithinTolerance(kInfinity, kNaN, 1e-6));
  EXPECT_FALSE(IsSmallerWithinTolerance(-kInfinity, kNaN, 1e-6));
  EXPECT_FALSE(IsSmallerWithinTolerance(0.0, kNaN, 1e-6));

  EXPECT_TRUE(IsSmallerWithinTolerance(-5.0 + 1e-6, -5.0, 1e-6));
  EXPECT_FALSE(IsSmallerWithinTolerance(-5.0 + 1e-6, -5.0, 1e-8));
  EXPECT_TRUE(IsSmallerWithinTolerance(1.0, 1.0, 0.0));
  EXPECT_FALSE(IsSmallerWithinTolerance(
      1.0 + std::numeric_limits<double>::epsilon(), 1.0, 0.0));
}

TEST(IsIntegerWithinToleranceTest, BasicTest) {
  EXPECT_TRUE(IsIntegerWithinTolerance(4.9, .2));
  EXPECT_FALSE(IsIntegerWithinTolerance(4.9, .05));

  EXPECT_TRUE(IsIntegerWithinTolerance(5.1, .2));
  EXPECT_FALSE(IsIntegerWithinTolerance(5.1, .05));
}

TEST(IsIntegerWithinToleranceTest, InfTest) {
  EXPECT_FALSE(IsIntegerWithinTolerance(kInfinity, 100.0));
  EXPECT_FALSE(IsIntegerWithinTolerance(-kInfinity, 100.0));
  EXPECT_FALSE(IsIntegerWithinTolerance(kInfinity, kInfinity));
  EXPECT_FALSE(IsIntegerWithinTolerance(-kInfinity, kInfinity));
}

TEST(GetBestScalingOfDoublesToInt64Test, ErrorCases) {
  const double kInfinity = std::numeric_limits<double>::infinity();
  std::vector<double> input{0, 1, 2, 3};
  double scale;
  double error;

  input[1] = kInfinity;
  GetBestScalingOfDoublesToInt64(input, uint64_t{1} << 60, &scale, &error);
  EXPECT_EQ(error, kInfinity);

  input[1] = -kInfinity;
  GetBestScalingOfDoublesToInt64(input, uint64_t{1} << 60, &scale, &error);
  EXPECT_EQ(error, kInfinity);

  input[1] = std::numeric_limits<double>::quiet_NaN();
  GetBestScalingOfDoublesToInt64(input, uint64_t{1} << 60, &scale, &error);
  EXPECT_EQ(error, kInfinity);

  input[1] = std::numeric_limits<double>::signaling_NaN();
  GetBestScalingOfDoublesToInt64(input, uint64_t{1} << 60, &scale, &error);
  EXPECT_EQ(error, kInfinity);

  // Just to show that it works with 0.
  input[1] = 0;
  GetBestScalingOfDoublesToInt64(input, uint64_t{1} << 60, &scale, &error);
  EXPECT_EQ(error, 0);

  // And note that the max_absolute_sum negative also lead to an error.
  GetBestScalingOfDoublesToInt64(input, -1, &scale, &error);
  EXPECT_EQ(error, kInfinity);
}

TEST(GetBestScalingOfDoublesToInt64Test, AllZeroVector) {
  std::vector<double> input(1000, 0.0);
  double scale;
  double error;
  GetBestScalingOfDoublesToInt64(input, uint64_t{1} << 60, &scale, &error);
  EXPECT_EQ(error, 0.0);
  EXPECT_EQ(scale, 1.0);
}

TEST(GetBestScalingOfDoublesToInt64Test, ZeroBounds) {
  std::vector<double> input(1000, 50.0);
  std::vector<double> lb(1000, 0.0);
  std::vector<double> ub(1000, 0.0);
  const double scale =
      GetBestScalingOfDoublesToInt64(input, lb, ub, uint64_t{1} << 60);
  EXPECT_EQ(scale, 1.0);

  double error;
  double abs_error;
  ComputeScalingErrors(input, lb, ub, scale, &error, &abs_error);
  EXPECT_EQ(error, 0.0);
  EXPECT_EQ(abs_error, 0.0);
}

TEST(GetBestScalingOfDoublesToInt64Test, PowerOfTwo) {
  std::vector<double> input{std::ldexp(1.0, 100), std::ldexp(-1.0, 10),
                            std::ldexp(1.0, -10)};
  double scale;
  double error;
  GetBestScalingOfDoublesToInt64(input, int64_t{1} << 60, &scale, &error);
  EXPECT_EQ(scale, std::ldexp(1.0, 60 - 100));
  EXPECT_EQ(error, 1.0);  // The last value just disappeared...
}

TEST(GetBestScalingOfDoublesToInt64Test, MaxSum) {
  std::vector<double> input{3, -3, 5, 0, 8};
  double scale;
  double error;

  // The sum of the input absolute values is 19.
  GetBestScalingOfDoublesToInt64(input, 19, &scale, &error);
  EXPECT_EQ(scale, 1.0);
  EXPECT_EQ(error, 0.0);

  // If we use a lower value, then the number needs to be scaled down.
  GetBestScalingOfDoublesToInt64(input, 18, &scale, &error);
  EXPECT_EQ(scale, 0.5);

  // We loose the bit at 1 from the 3s and 5.
  EXPECT_THAT(1.0 / 3.0,
              WithinAbsoluteOrRelativeTolerances(error, 1e-10, 1e-10));
}

TEST(GetBestScalingOfDoublesToInt64Test, MaxSumAboveDoubleExactInt) {
  constexpr int64_t kMaxLimit = std::numeric_limits<int64_t>::max() / 2;
  double scale = 0.0;
  double error = 0.0;

  // static_cast<double>(kMaxLimit) rounds up to 2^62; make sure scaling stays
  // <= kMaxLimit (2^62 - 1) instead of picking 2^62.
  GetBestScalingOfDoublesToInt64({1.0}, kMaxLimit, &scale, &error);
  EXPECT_EQ(scale, std::ldexp(1.0, 61));
  EXPECT_EQ(error, 0.0);

  // 1.5 * 2^61 = 3 * 2^60 <= kMaxLimit.
  GetBestScalingOfDoublesToInt64({1.5}, kMaxLimit, &scale, &error);
  EXPECT_EQ(scale, std::ldexp(1.0, 61));
  EXPECT_EQ(error, 0.0);

  // The bounded overload also caps individual scaled coefficients to <= 2^53.
  const double bounded_scale = GetBestScalingOfDoublesToInt64(
      /*input=*/{1.0}, /*lb=*/{0.0}, /*ub=*/{1.0}, kMaxLimit);
  EXPECT_EQ(bounded_scale, std::ldexp(1.0, 53));
}

void CheckNoError(absl::Span<const double> input, double scale) {
  for (double x : input) {
    EXPECT_EQ(std::round(x * scale) / scale, x);
  }
}

TEST(GetBestScalingOfDoublesToInt64Test, NoErrorForIntegers) {
  const int64_t max_mantissa = (1LL << std::numeric_limits<double>::digits) - 1;
  std::vector<double> input{max_mantissa, 1, 123456789, 0, -max_mantissa, -10};
  double scale;
  double error;
  GetBestScalingOfDoublesToInt64(input, int64_t{1} << 60, &scale, &error);
  EXPECT_EQ(scale, 32.0);  // This depends on the limit 1LL << 60.
  EXPECT_EQ(error, 0.0);
  CheckNoError(input, scale);

  // Note that if the exponent of all number are shifted, then this still work.
  for (int i = 0; i < input.size(); ++i) {
    input[i] = std::ldexp(input[i], -123);
  }
  GetBestScalingOfDoublesToInt64(input, int64_t{1} << 60, &scale, &error);
  EXPECT_EQ(scale, std::ldexp(32.0, 123));
  EXPECT_EQ(error, 0.0);
  CheckNoError(input, scale);
}

TEST(GetBestScalingOfDoublesToInt64Test, NoErrorForCloseDoubles) {
  std::mt19937 random(12345);
  std::vector<double> input;
  // Because std::numeric_limits<double>::digits is 53, we can represent
  // them exactly with a scale of 2^52, and their sum will still stay below
  // the specified limit (because we just sum 2^10 of them).
  for (int i = 0; i < 1024; ++i) {
    input.push_back(absl::Uniform<double>(random, 1.0, 2.0));
  }
  double scale;
  double error;
  GetBestScalingOfDoublesToInt64(input, kint64max, &scale, &error);
  EXPECT_EQ(error, 0.0);
  EXPECT_EQ(scale, int64_t{1} << 52);
  CheckNoError(input, scale);

  // Now, if we sum some more, then we will need a lower scale and we will loose
  // one bit of precision.
  for (int i = 0; i < 1024; ++i) {
    input.push_back(-absl::Uniform<double>(random, 1.0, 2.0));
  }
  GetBestScalingOfDoublesToInt64(input, kint64max, &scale, &error);
  EXPECT_EQ(error, std::numeric_limits<double>::epsilon());
  EXPECT_EQ(scale, int64_t{1} << 51);
}

TEST(GetBestScalingOfDoublesToInt64Test, BoundOnSumIsCorrect) {
  std::mt19937 random(12345);
  const double x = static_cast<double>((1LL << 32) - 1);
  std::vector<double> input{1.0, x - 1, std::ldexp(x, 32)};
  double scale;
  double error;
  GetBestScalingOfDoublesToInt64(input, kint64max, &scale, &error);

  // Scaling by 0.5 is not enough, because the sum will be kint64max + 1
  // as shown by the following 3 lines:
  EXPECT_EQ(1, static_cast<int64_t>(std::round(input[0] * 0.5)));
  EXPECT_EQ((int64_t{1} << 31) - 1,
            static_cast<int64_t>(std::round(input[1] * 0.5)));
  EXPECT_EQ(((int64_t{1} << 32) - 1) << 31,
            static_cast<int64_t>(std::round(input[2] * 0.5)));

  EXPECT_GT(error, 0.0);
  EXPECT_EQ(scale, 1.0 / 4.0);

  // If x[0] is zero, then we can scale everyting by 0.5 without error.
  input[0] = 0;
  GetBestScalingOfDoublesToInt64(input, kint64max, &scale, &error);
  EXPECT_EQ(error, 0.0);
  CheckNoError(input, scale);
  EXPECT_EQ(scale, 0.5);
}

TEST(GetBestScalingOfDoublesToInt64Test, Infinity) {
  std::vector<double> input{1e-313};
  double scale;
  double error;
  GetBestScalingOfDoublesToInt64(input, kint64max, &scale, &error);
  EXPECT_LT(scale, std::numeric_limits<double>::infinity());
  EXPECT_EQ(scale,
            std::ldexp(1.0, std::numeric_limits<double>::max_exponent - 1));
}

TEST(GetBestScalingOfDoublesToInt64Test, Robustness) {
  std::mt19937 random(12345);
  std::vector<double> input;
  double scale;
  double error;
  for (int i = 0; i < 1024; ++i) {
    input.clear();

    // Generate i "garbage" doubles.
    for (int j = 0; j < i; ++j) {
      input.push_back(std::bit_cast<double>(absl::Uniform<uint64_t>(random)));
    }

    // Verify that nothing crash and that the value seems reasonable.
    GetBestScalingOfDoublesToInt64(input, kint64max, &scale, &error);
    if (error != std::numeric_limits<double>::infinity()) {
      CHECK_GT(scale, 0);
      CHECK_GE(error, 0);
      CHECK_LE(error, 1);
    }
  }
}

TEST(ComputeGcdOfRoundedDoublesTest, BasicTest) {
  EXPECT_EQ(1, ComputeGcdOfRoundedDoubles({}, 1.0));
  EXPECT_EQ(1, ComputeGcdOfRoundedDoubles({0.1, -0.2, 0.3}, 1.0));
  EXPECT_EQ(10, ComputeGcdOfRoundedDoubles({50, 0, 40, 60}, 1.0));
  EXPECT_EQ(1, ComputeGcdOfRoundedDoubles({7, 5, 25, 14}, 1.0));
  EXPECT_EQ(1, ComputeGcdOfRoundedDoubles({-7, -5, 25, -14}, 1.0));
  EXPECT_EQ(7, ComputeGcdOfRoundedDoubles({7, 0}, 1.0));
  EXPECT_EQ(7, ComputeGcdOfRoundedDoubles({0, 7}, 1.0));
  EXPECT_EQ(7, ComputeGcdOfRoundedDoubles({-7, 0}, 1.0));
  EXPECT_EQ(7, ComputeGcdOfRoundedDoubles({0, -7}, 1.0));
  EXPECT_EQ(18, ComputeGcdOfRoundedDoubles({1, 0, 2, 3}, 18.0));
  EXPECT_EQ(18, ComputeGcdOfRoundedDoubles({1, 0, 2, 3}, -18.0));
}

TEST(ComputeScalingErrorTest, BasicTest) {
  std::vector<double> coeffs = {1.1, 0.7, -1.3};
  std::vector<double> lbs = {0, 0, 0};
  std::vector<double> ubs = {10, 10, 10};
  double coeff_relative_error;
  double sum_max_error;
  ComputeScalingErrors(coeffs, lbs, ubs, /*scaling_factor=*/1,
                       &coeff_relative_error, &sum_max_error);

  // The biggest relative error is on the coeff 0.7 that is rounded to 1.
  EXPECT_NEAR(coeff_relative_error, 0.3 / 0.7, 1e-10);

  // The maximum sum difference is obtained on {0, 10, 10} where the exact sum
  // is (0.7 - 1.3) * 10 and the rounded one is (1 - 1) * 10.
  EXPECT_NEAR(sum_max_error, 6.0, 1e-10);
}

TEST(TightScalingErrorHelperTest, BasicLowerBound) {
  TightScalingErrorHelper helper;
  // 1.4 * x0 + 0.7 * x1 >= 14.0, with x0, x1 in [0, 10].
  // With scaling_factor = 1.0:
  //   scaled_coeffs = {1.4, 0.7}, rounded_coeffs = {1.0, 1.0}
  //   deltas = {-0.4, +0.3}, ratios = {-0.4 / 1.4, +0.3 / 0.7}
  // To reach activity 14.0 while minimizing rounded activity, we pick x0 = 10
  // (gives activity 14.0, delta_sum = -0.4 * 10 = -4.0).
  // Indeed at (x0, x1) = (10, 0), scaled = 14.0 and rounded = 10.0.
  helper.LoadUnscaledConstraint(/*input_coeffs=*/{1.4, 0.7},
                                /*input_lbs=*/{0, 0},
                                /*input_ubs=*/{10, 10});
  helper.LoadScalingFactor(1.0);
  EXPECT_NEAR(helper.GetLowerBoundRoundingError(14.0), 4.0, 1e-10);

  // For unrounding: rounded constraint is 1.0 * x0 + 1.0 * x1 >= 10.0.
  // Deltas (scaled - rounded) are {+0.4, -0.3}.
  // Minimum scaled activity at x0 + x1 >= 10.0 is at (x0, x1) = (0, 10),
  // where rounded = 10.0 and scaled = 7.0 (error = 3.0).
  EXPECT_NEAR(helper.GetLowerBoundUnroundingError(10.0), 3.0, 1e-10);
  TightSum lb_sum;
  lb_sum.Add(10);
  EXPECT_NEAR(helper.GetUnroundingLowerBoundError(lb_sum).TightLowerBound(),
              -3.0, 1e-10);
}

TEST(TightScalingErrorHelperTest, BasicUpperBound) {
  TightScalingErrorHelper helper;
  // 0.6 * x0 + 1.4 * x1 <= 6.0, with x0, x1 in [0, 10].
  // With scaling_factor = 1.0:
  //   scaled_coeffs = {0.6, 1.4}, rounded_coeffs = {1.0, 1.0}.
  // At (x0, x1) = (10, 0), scaled activity is 6.0 <= 6.0, while rounded
  // activity is 1.0 * 10 + 1.0 * 0 = 10.0 (exceeds 6.0 by +4.0).
  helper.LoadUnscaledConstraint(/*input_coeffs=*/{0.6, 1.4},
                                /*input_lbs=*/{0, 0},
                                /*input_ubs=*/{10, 10});
  helper.LoadScalingFactor(1.0);
  EXPECT_NEAR(helper.GetUpperBoundRoundingError(6.0), 4.0, 1e-10);

  // For unrounding: rounded constraint is 1.0 * x0 + 1.0 * x1 <= 10.0.
  // Maximum scaled activity at x0 + x1 <= 10.0 is at (x0, x1) = (0, 10),
  // where rounded = 10.0 and scaled = 14.0 (exceeds 10.0 by +4.0).
  EXPECT_NEAR(helper.GetUpperBoundUnroundingError(10.0), 4.0, 1e-10);
  TightSum ub_sum;
  ub_sum.Add(10);
  EXPECT_NEAR(helper.GetUnroundingUpperBoundError(ub_sum).TightUpperBound(),
              4.0, 1e-10);

  // Regression test where delta == coeff (0.5) and slack requires > 53 bits of
  // precision due to a large upper bound.
  helper.LoadUnscaledConstraint(/*input_coeffs=*/{0.5},
                                /*input_lbs=*/{-1},
                                /*input_ubs=*/{2085585672099744623LL});
  helper.LoadScalingFactor(1.0);
  EXPECT_DOUBLE_EQ(helper.GetUpperBoundRoundingError(1.5), 1.5);
}

TEST(TightScalingErrorHelperTest, NonZeroBoundsAndNegativeCoeffs) {
  TightScalingErrorHelper helper;
  // 1.4 * x0 >= 14.0 with x0 in [10, 20], scaling_factor = 1.0.
  // Here min_activity = 14.0 (so slack = 0.0 at ct_lb = 14.0).
  // x0 = 10 satisfies 1.4 * 10 >= 14.0, and its rounded activity is 1.0 * 10 =
  // 10.0, so the rounding error at ct_lb = 14.0 is -4.0.
  helper.LoadUnscaledConstraint(/*input_coeffs=*/{1.4},
                                /*input_lbs=*/{10},
                                /*input_ubs=*/{20});
  helper.LoadScalingFactor(1.0);
  EXPECT_NEAR(helper.GetLowerBoundRoundingError(14.0), 4.0, 1e-10);

  // Similarly with a negative coefficient: -0.6 * x0 >= -3.0 with x0 in
  // [0, 10] (canonicalized to 0.6 * y0 >= -3.0 with y0 in [-10, 0]).
  // At x0 = 5, scaled = -3.0 >= -3.0, rounded = -1.0 * 5 = -5.0 (error = -2.0).
  helper.LoadUnscaledConstraint(/*input_coeffs=*/{-0.6},
                                /*input_lbs=*/{0},
                                /*input_ubs=*/{10});
  helper.LoadScalingFactor(1.0);
  EXPECT_NEAR(helper.GetLowerBoundRoundingError(-3.0), 2.0, 1e-10);
}

TEST(TightScalingErrorHelperTest, BruteForceComparisonWithAllIntegerSolutions) {
  absl::BitGen random;
  TightScalingErrorHelper helper;
  for (int trial = 0; trial < 50; ++trial) {
    std::vector<double> coeffs(3);
    std::vector<int64_t> lbs(3);
    std::vector<int64_t> ubs(3);
    for (int i = 0; i < 3; ++i) {
      coeffs[i] = absl::Uniform<double>(random, 0.2, 2.5) *
                  (absl::Bernoulli(random, 0.5) ? 1.0 : -1.0);
      const int lb = absl::Uniform<int>(random, -3, 3);
      const int ub = lb + absl::Uniform<int>(random, 1, 6);
      lbs[i] = lb;
      ubs[i] = ub;
    }
    const double scaling_factor = 1.0;

    // Enumerate all integer points in the domain and record exact/rounded sums.
    struct PointActivity {
      double scaled;
      double rounded;
    };
    std::vector<PointActivity> activities;
    double min_scaled = kInfinity;
    double max_scaled = -kInfinity;
    double min_rounded = kInfinity;
    double max_rounded = -kInfinity;
    for (int x0 = lbs[0]; x0 <= ubs[0]; ++x0) {
      for (int x1 = lbs[1]; x1 <= ubs[1]; ++x1) {
        for (int x2 = lbs[2]; x2 <= ubs[2]; ++x2) {
          const int x[3] = {x0, x1, x2};
          double scaled = 0.0;
          double rounded = 0.0;
          for (int i = 0; i < 3; ++i) {
            const double sc = coeffs[i] * scaling_factor;
            scaled += sc * x[i];
            rounded += std::round(sc) * x[i];
          }
          activities.push_back({scaled, rounded});
          min_scaled = std::min(min_scaled, scaled);
          max_scaled = std::max(max_scaled, scaled);
          min_rounded = std::min(min_rounded, rounded);
          max_rounded = std::max(max_rounded, rounded);
        }
      }
    }

    helper.LoadUnscaledConstraint(coeffs, lbs, ubs);
    helper.LoadScalingFactor(scaling_factor);

    const double ct_lb = absl::Uniform<double>(random, min_scaled, max_scaled);
    const double ct_ub = absl::Uniform<double>(random, min_scaled, max_scaled);
    const double lb_round_err = helper.GetLowerBoundRoundingError(ct_lb);
    const double ub_round_err = helper.GetUpperBoundRoundingError(ct_ub);
    for (const auto& act : activities) {
      if (act.scaled >= ct_lb) {
        EXPECT_GE(act.rounded, ct_lb - lb_round_err - 1e-9);
      }
      if (act.scaled <= ct_ub) {
        EXPECT_LE(act.rounded, ct_ub + ub_round_err + 1e-9);
      }
    }

    const double r_lb = absl::Uniform<double>(random, min_rounded, max_rounded);
    const double r_ub = absl::Uniform<double>(random, min_rounded, max_rounded);
    const double lb_unround_err = helper.GetLowerBoundUnroundingError(r_lb);
    const double ub_unround_err = helper.GetUpperBoundUnroundingError(r_ub);
    TightSum r_lb_sum;
    r_lb_sum.Add(r_lb);
    const double lb_unround_tight =
        -helper.GetUnroundingLowerBoundError(r_lb_sum).TightLowerBound();
    TightSum r_ub_sum;
    r_ub_sum.Add(r_ub);
    const double ub_unround_tight =
        helper.GetUnroundingUpperBoundError(r_ub_sum).TightUpperBound();
    EXPECT_DOUBLE_EQ(lb_unround_err, lb_unround_tight);
    EXPECT_DOUBLE_EQ(ub_unround_err, ub_unround_tight);
    for (const auto& act : activities) {
      if (act.rounded >= r_lb) {
        EXPECT_GE(act.scaled, r_lb - lb_unround_err - 1e-9);
      }
      if (act.rounded <= r_ub) {
        EXPECT_LE(act.scaled, r_ub + ub_unround_err + 1e-9);
      }
    }

    // Verify GetRoundingError for both relaxation and restriction modes.
    TightSum lb_relax_sum;
    lb_relax_sum.Add(ct_lb);
    lb_relax_sum.Add(helper.GetRelaxationLowerBoundError(lb_relax_sum));
    const int64_t lb_relax = lb_relax_sum.Int64Ceil().value();

    TightSum lb_restrict_sum;
    lb_restrict_sum.Add(ct_lb);
    lb_restrict_sum.Add(helper.GetRestrictionLowerBoundError(lb_restrict_sum));
    const int64_t lb_restrict = lb_restrict_sum.Int64Ceil().value();

    TightSum ub_relax_sum;
    ub_relax_sum.Add(ct_ub);
    ub_relax_sum.Add(helper.GetRelaxationUpperBoundError(ub_relax_sum));
    const int64_t ub_relax = ub_relax_sum.Int64Floor().value();

    TightSum ub_restrict_sum;
    ub_restrict_sum.Add(ct_ub);
    ub_restrict_sum.Add(helper.GetRestrictionUpperBoundError(ub_restrict_sum));
    const int64_t ub_restrict = ub_restrict_sum.Int64Floor().value();

    for (const auto& act : activities) {
      if (act.scaled >= ct_lb - 1e-12) {
        EXPECT_GE(std::round(act.rounded), lb_relax);
      }
      if (std::round(act.rounded) >= lb_restrict) {
        EXPECT_GE(act.scaled, ct_lb - 1e-9);
      }
      if (act.scaled <= ct_ub + 1e-12) {
        EXPECT_LE(std::round(act.rounded), ub_relax);
      }
      if (std::round(act.rounded) <= ub_restrict) {
        EXPECT_LE(act.scaled, ct_ub + 1e-9);
      }
    }
  }
}

TEST(TightScalingErrorHelperTest, GetRoundingErrorRestrictionIsTight) {
  TightScalingErrorHelper helper;
  // 1.4 * x0 + 0.6 * x1 >= 10.0 with x0 in [0, 10], x1 in [0, 20].
  // Rounded coefficients (scaling = 1.0) are {1.0, 1.0}.
  // On the hyperplane 1.4 * x0 + 0.6 * x1 = 10.0, the maximum of
  // (1 - 1.4) * x0 + (1 - 0.6) * x1 = -0.4 * x0 + 0.4 * x1 is at
  // (x0, x1) = (0, 10 / 0.6), where 10.0 + 0.4 * (10 / 0.6) = 16.666...,
  // so the tightest valid integer restriction x0 + x1 >= L' is L' = 17.
  helper.LoadUnscaledConstraint(/*input_coeffs=*/{1.4, 0.6},
                                /*input_lbs=*/{0, 0},
                                /*input_ubs=*/{10, 20});
  helper.LoadScalingFactor(1.0);
  TightSum lb_restrict_sum;
  lb_restrict_sum.Add(10.0);
  lb_restrict_sum.Add(helper.GetRestrictionLowerBoundError(lb_restrict_sum));
  EXPECT_EQ(lb_restrict_sum.Int64Ceil(), 17);

  TightSum lb_relax_sum;
  lb_relax_sum.Add(10.0);
  lb_relax_sum.Add(helper.GetRelaxationLowerBoundError(lb_relax_sum));
  // Minimum is at (x0, x1) = (10 / 1.4, 0), where 10.0 - 0.4 * (10 / 1.4) =
  // 7.1428..., whose ceiling is 8.
  EXPECT_EQ(lb_relax_sum.Int64Ceil(), 8);
}

TEST(TightScalingErrorHelperTest, GetRoundingErrorDeltaEqualsCoeff) {
  TightScalingErrorHelper helper;
  // 0.5 * x in [2.3, 2.3] with x in [0, 10]. The rounded coefficient is
  // round(0.5) = 1, so the rounding delta (1 - 0.5) equals the coefficient,
  // which exercises the split-item fast path of Optimize(). On the hyperplane
  // 0.5 * x = 2.3, x = 4.6, so the tightest integer bounds on the rounded
  // activity x are x >= 5 and x <= 4, both for relaxation and restriction.
  helper.LoadUnscaledConstraint(/*input_coeffs=*/{0.5}, /*input_lbs=*/{0},
                                /*input_ubs=*/{10});
  helper.LoadScalingFactor(1.0);

  TightSum lb_restrict_sum;
  lb_restrict_sum.Add(2.3);
  lb_restrict_sum.Add(helper.GetRestrictionLowerBoundError(lb_restrict_sum));
  EXPECT_EQ(lb_restrict_sum.Int64Ceil(), 5);

  TightSum lb_relax_sum;
  lb_relax_sum.Add(2.3);
  lb_relax_sum.Add(helper.GetRelaxationLowerBoundError(lb_relax_sum));
  EXPECT_EQ(lb_relax_sum.Int64Ceil(), 5);

  TightSum ub_restrict_sum;
  ub_restrict_sum.Add(2.3);
  ub_restrict_sum.Add(helper.GetRestrictionUpperBoundError(ub_restrict_sum));
  EXPECT_EQ(ub_restrict_sum.Int64Floor(), 4);

  TightSum ub_relax_sum;
  ub_relax_sum.Add(2.3);
  ub_relax_sum.Add(helper.GetRelaxationUpperBoundError(ub_relax_sum));
  EXPECT_EQ(ub_relax_sum.Int64Floor(), 4);
}

TEST(TightScalingErrorHelperTest, RelaxationCoversInexactScaledCoefficients) {
  // In IEEE-754 binary64, `c = 1.0 / 3.0` satisfies `3 * c = 1 - 2^-54`, which
  // is not a double: `float(3 * c) = 1.0`, the rounded coefficient is `1` and
  // the exact scaled coefficient lies in `[1 - 2^-53, 1]`.
  //
  // Scaling `c * x0 - x1 <= ub` by `3` with `ub = c - 2^-54` gives the exact
  // scaled constraint `(1 - 2^-54) * x0 - 3 * x1 <= 1 - 4 * 2^-54`, satisfied
  // by `(x0, x1) = (1000, 333)` whose rounded activity is `1000 - 999 = 1`.
  // The relaxation error must thus be at least `4 * 2^-54`, while an error
  // computed from the rounded double coefficient alone would be `0`.
  const double c = 1.0 / 3.0;
  const double ub = std::nextafter(c, 0.0);
  TightScalingErrorHelper helper;
  helper.LoadUnscaledConstraint(/*input_coeffs=*/{c, -1.0},
                                /*input_lbs=*/{0, 0},
                                /*input_ubs=*/{1000, 1000});
  helper.LoadScalingFactor(3.0);

  TightSum ub_relax_sum;
  ub_relax_sum.AddProd(ub, 3.0);
  const TightSum& error = helper.GetRelaxationUpperBoundError(ub_relax_sum);
  EXPECT_GE(error.TightLowerBound(), std::ldexp(4.0, -54));
  EXPECT_LE(error.TightUpperBound(), std::ldexp(1.0, -40));
  ub_relax_sum.Add(error);
  EXPECT_EQ(ub_relax_sum.Int64Floor(), 1);

  // The symmetric lower bound constraint `-c * x0 + x1 >= -ub`.
  helper.LoadUnscaledConstraint(/*input_coeffs=*/{-c, 1.0},
                                /*input_lbs=*/{0, 0},
                                /*input_ubs=*/{1000, 1000});
  helper.LoadScalingFactor(3.0);
  TightSum lb_relax_sum;
  lb_relax_sum.AddProd(-ub, 3.0);
  lb_relax_sum.Add(helper.GetRelaxationLowerBoundError(lb_relax_sum));
  EXPECT_EQ(lb_relax_sum.Int64Ceil(), -1);
}

TEST(TightScalingErrorHelperTest,
     RelaxationCoversIntervalUnscaledCoefficients) {
  // In IEEE-754 binary64, `q = 1.0 / 3.0` rounds down (`3 * q = 1 - 2^-54`), so
  // `1 - 3 * q = +2^-54 > 0`. On `(1/3) * x0 - x1 >= 0` with `x0` in
  // `[1000, 3000]` and `x1` in `[0, 1000]` scaled by `3`, the exact point
  // `(x0, x1) = (1002, 334)` is feasible with rounded activity `0`, whereas
  // treating `q` as exact tightens the lower bound to `ceil(1000 * 2^-54) = 1`.
  // Passing the 1-ulp interval `[q, FastStepUp(q)]` keeps the lower bound at 0.
  const double q = 1.0 / 3.0;
  const double q_ub = FastStepUp(q);
  TightScalingErrorHelper helper;
  helper.LoadUnscaledConstraint(/*input_coeffs=*/{q, -1.0},
                                /*input_coeffs_lb=*/{q, -1.0},
                                /*input_coeffs_ub=*/{q_ub, -1.0},
                                /*input_lbs=*/{1000, 0},
                                /*input_ubs=*/{3000, 1000});
  helper.LoadScalingFactor(3.0);

  TightSum lb_relax_sum;
  lb_relax_sum.Add(0.0);
  lb_relax_sum.Add(helper.GetRelaxationLowerBoundError(lb_relax_sum));
  EXPECT_EQ(lb_relax_sum.Int64Ceil(), 0);
}

TEST(SafeDoubleToInt64Test, BasicCases) {
  const int64_t kMax = kint64max;
  const int64_t kMin = kint64min;
  const int64_t max53 = (int64_t{1} << 53) - 1;

  // Arbitrary behavior for nans.
  EXPECT_EQ(SafeDoubleToInt64(std::numeric_limits<double>::quiet_NaN()), 0);
  EXPECT_EQ(SafeDoubleToInt64(std::numeric_limits<double>::signaling_NaN()), 0);

  EXPECT_EQ(SafeDoubleToInt64(static_cast<double>(kMax)), kMax);
  EXPECT_EQ(SafeDoubleToInt64(kInfinity), kMax);

  // Transition for max.
  for (int i = 0; i < 512; ++i) {
    ASSERT_EQ(SafeDoubleToInt64(static_cast<double>(kMax - i)), kMax);
  }
  for (int i = 512; i < 1024 + 511; ++i) {
    ASSERT_EQ(SafeDoubleToInt64(static_cast<double>(kMax - i)), kMax - 1023);
  }
  ASSERT_EQ(SafeDoubleToInt64(static_cast<double>(kMax - 1024 - 511)),
            kMax - 2047);

  // Transition for max precision.
  for (int i = 0; i < 10; ++i) {
    EXPECT_EQ(SafeDoubleToInt64(static_cast<double>(max53 - i)), max53 - i);
  }
  int num_error = 0;
  for (int i = 0; i < 10; ++i) {
    if (SafeDoubleToInt64(static_cast<double>(max53 + i)) != max53 + i) {
      ++num_error;
    }
  }
  EXPECT_EQ(num_error, 4);

  // static_cast just truncates the number.
  EXPECT_EQ(SafeDoubleToInt64(0.1), 0);
  EXPECT_EQ(SafeDoubleToInt64(0.9), 0);

  EXPECT_EQ(SafeDoubleToInt64(static_cast<double>(kMin)), kMin);
  EXPECT_EQ(SafeDoubleToInt64(-kInfinity), kMin);
}

TEST(RoundScaledBoundTest, LowerAndUpperBounds) {
  EXPECT_EQ(RoundScaledLowerBound(-kInfinity, 1e-6), -kInfinity);
  EXPECT_EQ(RoundScaledLowerBound(kInfinity, 1e-6), kInfinity);
  EXPECT_EQ(RoundScaledUpperBound(-kInfinity, 1e-6), -kInfinity);
  EXPECT_EQ(RoundScaledUpperBound(kInfinity, 1e-6), kInfinity);

  // Snaps to nearest integer when within tolerance, otherwise rounds outward.
  EXPECT_DOUBLE_EQ(RoundScaledLowerBound(2.9999995, 1e-6), 3.0);
  EXPECT_DOUBLE_EQ(RoundScaledLowerBound(2.99999, 1e-6), 2.0);
  EXPECT_DOUBLE_EQ(RoundScaledLowerBound(3.1, 1e-6), 3.0);
  EXPECT_DOUBLE_EQ(RoundScaledUpperBound(-2.9999995, 1e-6), -3.0);
  EXPECT_DOUBLE_EQ(RoundScaledUpperBound(-2.99999, 1e-6), -2.0);
  EXPECT_DOUBLE_EQ(RoundScaledUpperBound(-3.1, 1e-6), -3.0);

  // Avoids returning -0.0.
  EXPECT_FALSE(std::signbit(RoundScaledLowerBound(-0.0, 0.0)));
  EXPECT_FALSE(std::signbit(RoundScaledUpperBound(-0.0, 0.0)));
  EXPECT_FALSE(std::signbit(RoundScaledUpperBound(-1e-9, 1e-6)));
}

TEST(FindRationalFactorTest, AllRationalNumberAreRecovered) {
  for (int64_t p = 1; p < 100; ++p) {
    for (int64_t q = 1; q < 1000; ++q) {
      ASSERT_EQ(FindRationalFactor(static_cast<double>(p) / q),
                q / std::gcd(p, q))
          << p << " " << q;
    }
  }
}

TEST(FindRationalFactorTest, ComparisonWithTrivialAlgo) {
  absl::BitGen random;
  const uint32_t limit = 1000;

  // Note(fdid): If the tolerance is low enough, then because continuous
  // fractions jump from one rational approximation to the next best one, and we
  // use "relative tolerance" the results might not match. But with a high
  // enough tolerance, they will always match.
  const double tolerance = 1e-7;
  for (uint32_t i = 0; i < 1000; ++i) {
    const double x = absl::Uniform<double>(random, 0.0, 100.0);
    int64_t best = 0;
    for (uint32_t candidate = 1; candidate < limit; ++candidate) {
      if (std::abs(x * candidate - std::round(x * candidate)) <
          candidate * tolerance) {
        best = candidate;
        break;
      }
    }
    ASSERT_EQ(best, FindRationalFactor(x, limit, tolerance));
  }
}

TEST(FindRationalFactorTest, EdgeCases) {
  // Leave as much room to FindRationalFactorTest() as possible.
  constexpr int64_t kLimit = kint64max;
  // The lowest meaningful tolerance is the maximum precision of a double.
  constexpr double kTolerance = std::numeric_limits<double>::epsilon();

  // Aggregate a bunch of values to try, especially edge cases.
  std::vector<int64_t> values_to_test;
  // Starters
  for (int64_t v = 1; v < 20; ++v) values_to_test.push_back(v);
  // Easy to debug
  for (int64_t v : {1000, 1000000, 1000000000}) values_to_test.push_back(v);
  // Some primes
  for (int64_t v : {6359, 6361, 6367, 6373, 6379}) values_to_test.push_back(v);
  // High-end bucket
  for (int64_t v = kLimit; v >= kLimit - 200; --v) {
    values_to_test.push_back(v);
  }

  const size_t num_factors = values_to_test.size() * values_to_test.size();
  size_t num_failures = 0;
  for (int64_t p : values_to_test) {
    for (int64_t q : values_to_test) {
      const double x = static_cast<double>(p) / static_cast<double>(q);
      const double absolute_tolerance = x * kTolerance;
      const int64_t factor = FindRationalFactor(x, kLimit, absolute_tolerance);
      if (factor == 0) {
        // Expect some failures due to fractions made of huge numbers.
        ++num_failures;
        continue;
      }
      // Assess the precision.
      ASSERT_LT(std::abs(factor * x - std::round(factor * x)),
                factor * absolute_tolerance)
          << p << " " << q;
    }
  }
  // Acceptable percentage of failures.
  EXPECT_LT(100.0 * num_failures / num_factors, 0.5);
}

TEST(FindBestScalingAndComputeErrorsTest,
     RecoversRationalFactorsFromTruncatedDecimalsAndShiftedPowersOfTwo) {
  double rel_error = 0.0;
  double sum_error = 0.0;

  // 8-digit MPS decimals for {-1, 1/450, 3/450, 5/450} (as in neos-957143):
  // odd factor 225 * 2 = 450 gives exact integer coefficients {-450, 1, 3, 5}.
  {
    const std::vector<double> coeffs = {-1.0, 0.0022222222, 0.0066666667,
                                        0.0111111111};
    const std::vector<double> lbs(4, 0.0);
    const std::vector<double> ubs(4, 1.0);
    const double factor = FindBestScalingAndComputeErrors(
        coeffs, lbs, ubs, /*max_absolute_activity=*/int64_t{1} << 50,
        /*wanted_absolute_activity_precision=*/1e-4, &rel_error, &sum_error);
    EXPECT_DOUBLE_EQ(factor, 450.0);
    EXPECT_LT(sum_error / factor, 1e-6);
  }

  // 8-digit MPS decimals for {1/1440, 1/6} (as in tbfp-network):
  // odd factor 45 * 32 = 1440 gives exact integer coefficients {1, 240}.
  {
    const std::vector<double> coeffs = {0.00069444444, 0.16666667};
    const std::vector<double> lbs = {0.0, 0.0};
    const std::vector<double> ubs = {1.0, 1.0};
    const double factor = FindBestScalingAndComputeErrors(
        coeffs, lbs, ubs, /*max_absolute_activity=*/int64_t{1} << 50,
        /*wanted_absolute_activity_precision=*/1e-4, &rel_error, &sum_error);
    EXPECT_DOUBLE_EQ(factor, 1440.0);
    EXPECT_LT(sum_error / factor, 1e-6);
  }

  // Exact multiples of 1e-6 must still recover odd denominator 15625 (* 64 =
  // 1e6) rather than accepting an imprecise convergent at 1e-8.
  {
    BoundedLinearExpression expr;
    expr.AddTerm(1e-6, 0.0, 1e6);
    expr.AddTerm(3e-6, 0.0, 1e6);
    double max_sf = 0.0;
    const double factor = FindBestScalingAndComputeErrors(
        expr, /*max_absolute_activity=*/int64_t{1} << 50,
        /*wanted_absolute_activity_precision=*/1e-6, &rel_error, &sum_error,
        &max_sf);
    EXPECT_DOUBLE_EQ(factor, 1e6);
    EXPECT_DOUBLE_EQ(sum_error, 0.0);
    EXPECT_GT(max_sf, factor);

    double check_rel = 0.0;
    double check_sum = 0.0;
    ComputeScalingErrors(expr, factor, &check_rel, &check_sum);
    EXPECT_DOUBLE_EQ(check_rel, rel_error);
    EXPECT_DOUBLE_EQ(check_sum, sum_error);
  }

  // Exact rational 35762.8 = 178814 / 5 pre-divided by 2^10 = 1024 on a row
  // whose max_scaling_factor is 8192: still recovers 5 * 1024 = 5120.
  {
    const std::vector<double> coeffs = {35762.8, -1.0 / 1024.0};
    const std::vector<double> lbs = {0.0, 0.0};
    const std::vector<double> ubs = {100.0, 1024.0};
    const double factor = FindBestScalingAndComputeErrors(
        coeffs, lbs, ubs, /*max_absolute_activity=*/int64_t{1} << 35,
        /*wanted_absolute_activity_precision=*/1e-6, &rel_error, &sum_error);
    EXPECT_DOUBLE_EQ(factor, 5120.0);
    EXPECT_DOUBLE_EQ(sum_error, 0.0);
  }

  // Exact 7-decimal-place coefficients (as in blp-ic98) where `k - exp` only
  // strips part of the power-of-two denominator (e.g. `2^2` on `-1031.745096`)
  // and `FindRationalFactor` supplies an extra factor of 2 (`78125 * 8 =
  // 625000`).
  {
    const std::vector<double> coeffs = {-135.7299648, -1031.745096};
    const std::vector<double> lbs = {0.0, 0.0};
    const std::vector<double> ubs = {1000.0, 1000.0};
    const double factor = FindBestScalingAndComputeErrors(
        coeffs, lbs, ubs, /*max_absolute_activity=*/int64_t{1} << 50,
        /*wanted_absolute_activity_precision=*/1e-6, &rel_error, &sum_error);
    EXPECT_DOUBLE_EQ(factor, 625000.0);
    EXPECT_LT(sum_error / factor, 1e-9);
  }

  // Truncated decimal 1000/3 = 333.33333333 after continuous variable scaling
  // by 2^29 (as in timtab1CUTS): normalizing `< 0.5` coefficients into
  // `[0.5, 1.0)` still recovers odd factor 3 (`3 * 2^29`) instead of treating
  // `333.33333333 / 2^29 = 6.2e-7` as near-zero or over-shifting it by `2^k`.
  {
    const double s = std::ldexp(1.0, 29);
    const std::vector<double> coeffs = {227.0 / s, 333.33333333 / s};
    const std::vector<double> lbs = {0.0, 0.0};
    const std::vector<double> ubs = {59.0 * s, 59.0 * s};
    const double factor = FindBestScalingAndComputeErrors(
        coeffs, lbs, ubs, /*max_absolute_activity=*/int64_t{1} << 47,
        /*wanted_absolute_activity_precision=*/1e-4, &rel_error, &sum_error);
    EXPECT_DOUBLE_EQ(factor, 3.0 * s);
    EXPECT_LT(sum_error / factor, 1e-6);
  }
}

}  // namespace
}  // namespace operations_research
