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

#include "ortools/algorithms/mode_free_rounding_ops.h"

#include <cfenv>  // NOLINT(build/c++11): hardware rounding-mode test oracle.
#include <cmath>
#include <cstddef>
#include <limits>
#include <random>
#include <vector>

#include "absl/base/attributes.h"
#include "absl/log/check.h"
#include "gtest/gtest.h"

namespace operations_research {
namespace {

using FloatTraits =
    mode_free_rounding_ops_internal::ModeFreeRoundingTraits<float>;
static_assert(FloatTraits::kRescale == 0x1p+24f);
static_assert(FloatTraits::kInvRescale == 0x1p-24f);
static_assert(FloatTraits::kUnderflowThreshold == 0x1p-101f);
static_assert(FloatTraits::kRumpPhi == 0x1.000002p-24f);

using DoubleTraits =
    mode_free_rounding_ops_internal::ModeFreeRoundingTraits<double>;
static_assert(DoubleTraits::kRescale == 0x1p+53);
static_assert(DoubleTraits::kInvRescale == 0x1p-53);
static_assert(DoubleTraits::kUnderflowThreshold == 0x1p-968);
static_assert(DoubleTraits::kRumpPhi == 0x1.0000000000001p-53);

// RAII guard restoring the original hardware FPU rounding mode on scope exit.
class ScopedHardwareRoundingMode {
 public:
  explicit ScopedHardwareRoundingMode(const int mode)
      : original_mode_(std::fegetround()) {
    CHECK_EQ(std::fesetround(mode), 0);
  }
  ~ScopedHardwareRoundingMode() {
    CHECK_EQ(std::fesetround(original_mode_), 0);
  }

 private:
  int original_mode_;
};

// Evaluates `a + b` under hardware rounding `mode` (`FE_UPWARD` or
// `FE_DOWNWARD`) behind `volatile` loads/stores so the compiler cannot
// constant-fold or reorder across `std::fesetround`.
template <typename Float>
ABSL_ATTRIBUTE_NOINLINE Float HardwareAddOracle(const Float a, const Float b,
                                                const int mode) {
  const ScopedHardwareRoundingMode guard(mode);
  volatile Float va = a;
  volatile Float vb = b;
  volatile Float vr = va + vb;
  return vr;
}

// Evaluates `a - b` under hardware rounding `mode`.
template <typename Float>
ABSL_ATTRIBUTE_NOINLINE Float HardwareSubOracle(const Float a, const Float b,
                                                const int mode) {
  const ScopedHardwareRoundingMode guard(mode);
  volatile Float va = a;
  volatile Float vb = b;
  volatile Float vr = va - vb;
  return vr;
}

// Evaluates `a * b` under hardware rounding `mode`.
template <typename Float>
ABSL_ATTRIBUTE_NOINLINE Float HardwareMulOracle(const Float a, const Float b,
                                                const int mode) {
  const ScopedHardwareRoundingMode guard(mode);
  volatile Float va = a;
  volatile Float vb = b;
  volatile Float vr = va * vb;
  return vr;
}

// Evaluates `a / b` under hardware rounding `mode`.
template <typename Float>
ABSL_ATTRIBUTE_NOINLINE Float HardwareDivOracle(const Float a, const Float b,
                                                const int mode) {
  const ScopedHardwareRoundingMode guard(mode);
  volatile Float va = a;
  volatile Float vb = b;
  volatile Float vr = va / vb;
  return vr;
}

// Evaluates `std::sqrt(x)` under hardware rounding `mode`.
template <typename Float>
ABSL_ATTRIBUTE_NOINLINE Float HardwareSqrtOracle(const Float x,
                                                 const int mode) {
  const ScopedHardwareRoundingMode guard(mode);
  volatile Float vx = x;
  volatile Float vr = std::sqrt(vx);
  return vr;
}

// Returns true if `actual` and `expected` are both `NaN` or share the exact
// same IEEE 754 value and sign bit (including `-0.0` vs. `+0.0`), without
// reading uninitialized padding bytes on 80-bit `long double`.
template <typename Float>
bool BitExactOrBothNaN(const Float actual, const Float expected) {
  if (std::isnan(expected)) {
    return std::isnan(actual);
  }
  return actual == expected && std::signbit(actual) == std::signbit(expected);
}

// Builds a pool of special and boundary values for `Float` covering `NaN`,
// `+-infinity`, `+-max`, large/small exponent boundaries, powers of two, Rump
// `th1` and `th2` transition thresholds, subnormals, and signed zeros.
template <typename Float>
std::vector<Float> BuildSpecialPool() {
  using Limits = std::numeric_limits<Float>;
  using Traits = mode_free_rounding_ops_internal::ModeFreeRoundingTraits<Float>;
  const Float inf = Limits::infinity();
  const Float max_val = Limits::max();
  const Float min_norm = Limits::min();
  const Float eta = Limits::denorm_min();
  const Float th1 = Traits::kUnderflowThreshold;
  const Float th1_half = Float{0.5} * th1;
  const Float th2 = Float{2.0} * min_norm;
  const Float split_thresh = max_val * Traits::kInvRescale;
  const Float two_minus_ulp = std::nextafter(Float{2.0}, Float{0.0});
  return {
      Limits::quiet_NaN(),
      -inf,
      -max_val,
      std::nextafter(-max_val, Float{0.0}),
      -Float{0.5} * max_val,
      -split_thresh,
      -Float{3.0},
      -two_minus_ulp,
      -Float{1.5},
      -Float{1.0},
      -std::nextafter(Float{1.0}, Float{0.0}),
      -th1,
      -th1_half,
      -std::nextafter(th1_half, Float{0.0}),
      -th2,
      -min_norm,
      -Float{3.0} * eta,
      -eta,
      -Float{0.0},
      Float{0.0},
      eta,
      Float{3.0} * eta,
      min_norm,
      th2,
      std::nextafter(th1_half, Float{0.0}),
      th1_half,
      th1,
      std::nextafter(Float{1.0}, Float{0.0}),
      Float{1.0},
      Float{1.5},
      two_minus_ulp,
      Float{3.0},
      split_thresh,
      Float{0.5} * max_val,
      std::nextafter(max_val, Float{0.0}),
      max_val,
      inf,
  };
}

// Samples a random finite non-zero `Float` log-uniformly across all normal and
// subnormal exponent binades `[min_exponent - digits, max_exponent - 1]`.
template <typename Float>
Float SampleLogUniformFinite(std::mt19937_64& rng) {
  using Limits = std::numeric_limits<Float>;
  std::uniform_int_distribution<int> exp_dist(
      Limits::min_exponent - Limits::digits, Limits::max_exponent - 1);
  std::uniform_real_distribution<double> mant_dist(1.0, 2.0);
  std::bernoulli_distribution sign_dist(0.5);
  const Float mag =
      std::ldexp(static_cast<Float>(mant_dist(rng)), exp_dist(rng));
  return sign_dist(rng) ? -mag : mag;
}

// Reproduces Kashiwagi's published `kv::rop<double>::mul_up` (`emu.pdf` §4.3 /
// `kv/rdouble-nohwround.hpp` lines 225-248) to guard against subnormal
// re-rounding under-approximation bugs.
double KvReferenceMulUpWithFma(const double a, const double b) {
  constexpr double kTh1 = 0x1p-969;
  constexpr double kC1 = 0x1p+537;
  constexpr double kC2 = 0x1p-537;
  const double r = a * b;
  if (!std::isfinite(r)) {
    if (std::isnan(r) || !std::isfinite(a) || !std::isfinite(b)) {
      return r;
    }
    return r > 0.0 ? r : -std::numeric_limits<double>::max();
  }
  if (std::abs(r) < kTh1) {
    const double an = std::abs(a) > std::abs(b) ? a * kC1 : a;
    const double bn = std::abs(a) > std::abs(b) ? b : b * kC1;
    const double s_raw = an * bn;
    const double r2 = std::fma(an, bn, -s_raw);
    const double s = s_raw * kC2;
    if (s > r || (s == r && r2 > 0.0)) {
      return mode_free_rounding_ops_internal::NextUp(r);
    }
    return r;
  }
  const double r2 = std::fma(a, b, -r);
  return r2 > 0.0 ? mode_free_rounding_ops_internal::NextUp(r) : r;
}

template <typename Float>
class ModeFreeRoundingOpsTest : public ::testing::Test {};

// Includes `long double` (`!kOrdinalBijectionCompatible<long double>`) to
// verify that `mode_free_rounding_ops.h` works across arbitrary IEEE 754 binary
// floating-point types without ordinal bijection constraints.
using FloatingPointTypes = ::testing::Types<float, double, long double>;
TYPED_TEST_SUITE(ModeFreeRoundingOpsTest, FloatingPointTypes);

TEST(ModeFreeRoundingOpsLiteratureBugsTest,
     ResolvesAllEmuPdfAndKvCornerCasesInBinary64AndBinary32) {
  // 1. Kashiwagi `emu.pdf` §4.1: 6-flop `TwoSum` subtraction overflow.
  const double a_sum = 3.5630624444874539e+307;
  const double b_sum = -1.7976931348623157e+308;
  EXPECT_TRUE(BitExactOrBothNaN(AddRoundUp(a_sum, b_sum),
                                HardwareAddOracle(a_sum, b_sum, FE_UPWARD)));
  EXPECT_TRUE(BitExactOrBothNaN(AddRoundDown(a_sum, b_sum),
                                HardwareAddOracle(a_sum, b_sum, FE_DOWNWARD)));

  // 2. Kashiwagi `emu.pdf` §4.2: Veltkamp `split` overflow (`|a| > 2^996`) and
  // leading sub-product `a1 * b1` overflow (`x = DBL_MAX`, `a1 * b1 = +inf`).
  const double a_split = (2.0 - 0x1p-52) * 0x1p+1000;
  const double b_split = 0x1p-1022 + 0x1p-1074;
  EXPECT_TRUE(
      BitExactOrBothNaN(MulRoundUp(a_split, b_split),
                        HardwareMulOracle(a_split, b_split, FE_UPWARD)));
  EXPECT_TRUE(
      BitExactOrBothNaN(MulRoundDown(a_split, b_split),
                        HardwareMulOracle(a_split, b_split, FE_DOWNWARD)));

  const double a_prod = 6.929001713869936e+236;
  const double b_prod = 2.5944475251952003e+71;
  EXPECT_TRUE(BitExactOrBothNaN(MulRoundUp(a_prod, b_prod),
                                HardwareMulOracle(a_prod, b_prod, FE_UPWARD)));
  EXPECT_TRUE(
      BitExactOrBothNaN(MulRoundDown(a_prod, b_prod),
                        HardwareMulOracle(a_prod, b_prod, FE_DOWNWARD)));

  // 3. Kashiwagi `emu.pdf` §4.3: FMA residual underflow (`+eta / 2` rounds to
  // `0` under ties-to-even even with hardware `fma`).
  const double a_fma = 0x1p-485 - 0x1p-538;
  const double b_fma = 0x1p-484 - 0x1p-537;
  EXPECT_TRUE(BitExactOrBothNaN(MulRoundUp(a_fma, b_fma),
                                HardwareMulOracle(a_fma, b_fma, FE_UPWARD)));
  EXPECT_TRUE(BitExactOrBothNaN(MulRoundDown(a_fma, b_fma),
                                HardwareMulOracle(a_fma, b_fma, FE_DOWNWARD)));

  // 4. `kv` Bug 1A (`denorm_min * denorm_min`) & Bug 1B
  // (`(2^-520 + 2^-572) * 2^-520`): verify `KvReferenceMulUpWithFma`
  // under-approximates while `MulRoundUp` matches hardware `FE_UPWARD`.
  const double eta64 = std::numeric_limits<double>::denorm_min();
  EXPECT_EQ(KvReferenceMulUpWithFma(eta64, eta64), 0.0);
  EXPECT_EQ(MulRoundUp(eta64, eta64), eta64);
  EXPECT_TRUE(BitExactOrBothNaN(MulRoundUp(eta64, eta64),
                                HardwareMulOracle(eta64, eta64, FE_UPWARD)));

  const double a_norm_sub = 0x1p-520 + 0x1p-572;
  const double b_norm_sub = 0x1p-520;
  EXPECT_EQ(KvReferenceMulUpWithFma(a_norm_sub, b_norm_sub), 0x1p-1040);
  EXPECT_EQ(MulRoundUp(a_norm_sub, b_norm_sub), 0x1p-1040 + eta64);
  EXPECT_TRUE(
      BitExactOrBothNaN(MulRoundUp(a_norm_sub, b_norm_sub),
                        HardwareMulOracle(a_norm_sub, b_norm_sub, FE_UPWARD)));

  const float eta32 = std::numeric_limits<float>::denorm_min();
  const float a_norm_sub32 = 0x1p-63f + 0x1p-86f;
  const float b_norm_sub32 = 0x1p-63f;
  EXPECT_EQ(MulRoundUp(eta32, eta32), eta32);
  EXPECT_EQ(MulRoundUp(a_norm_sub32, b_norm_sub32), 0x1p-126f + eta32);
  EXPECT_TRUE(BitExactOrBothNaN(
      MulRoundUp(a_norm_sub32, b_norm_sub32),
      HardwareMulOracle(a_norm_sub32, b_norm_sub32, FE_UPWARD)));

  // 5. `kv` Bug 2 (`0.0 * 2^600` producing `NaN` when zero guard is omitted).
  EXPECT_TRUE(BitExactOrBothNaN(MulRoundUp(0.0, 0x1p+600),
                                HardwareMulOracle(0.0, 0x1p+600, FE_UPWARD)));
  EXPECT_TRUE(BitExactOrBothNaN(MulRoundUp(-0.0, 0x1p+600),
                                HardwareMulOracle(-0.0, 0x1p+600, FE_UPWARD)));

  // 6. `kv` Bug 3: finite quotient where `r * b` overflows to `+inf`.
  const double a_div = std::numeric_limits<double>::max();
  const double b_div = 2.0 - 0x1p-51;
  EXPECT_TRUE(BitExactOrBothNaN(DivRoundUp(a_div, b_div),
                                HardwareDivOracle(a_div, b_div, FE_UPWARD)));
  EXPECT_TRUE(BitExactOrBothNaN(DivRoundDown(a_div, b_div),
                                HardwareDivOracle(a_div, b_div, FE_DOWNWARD)));

  // 7. `kv` Bug 4 & 5: `sqrt(-0.0) == -0.0` and IEEE 754 Clause 6.3 signed
  // zeros across `-eta * 0.5`, `-eta + 0.25 * eta`, and `(+x) + (-x)`.
  EXPECT_TRUE(BitExactOrBothNaN(SqrtRoundUp(-0.0),
                                HardwareSqrtOracle(-0.0, FE_UPWARD)));
  EXPECT_TRUE(BitExactOrBothNaN(SqrtRoundDown(-0.0),
                                HardwareSqrtOracle(-0.0, FE_DOWNWARD)));
  EXPECT_TRUE(BitExactOrBothNaN(MulRoundUp(-eta64, 0.5),
                                HardwareMulOracle(-eta64, 0.5, FE_UPWARD)));
  EXPECT_TRUE(BitExactOrBothNaN(DivRoundUp(-eta64, 2.0),
                                HardwareDivOracle(-eta64, 2.0, FE_UPWARD)));
  EXPECT_TRUE(BitExactOrBothNaN(AddRoundDown(3.0, -3.0),
                                HardwareAddOracle(3.0, -3.0, FE_DOWNWARD)));
}

TYPED_TEST(ModeFreeRoundingOpsTest,
           ComputeBoundsForNonFiniteHandlesSpecialValues) {
  namespace rops = mode_free_rounding_ops_internal;
  using Float = TypeParam;
  using Limits = std::numeric_limits<Float>;
  const Float inf = Limits::infinity();
  const Float max_val = Limits::max();
  const Float nan = Limits::quiet_NaN();

  const DirectedBounds<Float> pos_overflow =
      rops::ComputeBoundsForNonFinite(max_val, max_val, inf);
  EXPECT_EQ(pos_overflow.down, max_val);
  EXPECT_EQ(pos_overflow.up, inf);

  const DirectedBounds<Float> neg_overflow =
      rops::ComputeBoundsForNonFinite(-max_val, -max_val, -inf);
  EXPECT_EQ(neg_overflow.down, -inf);
  EXPECT_EQ(neg_overflow.up, -max_val);

  const DirectedBounds<Float> exact_pos_inf =
      rops::ComputeBoundsForNonFinite(inf, Float{1.0}, inf);
  EXPECT_EQ(exact_pos_inf.down, inf);
  EXPECT_EQ(exact_pos_inf.up, inf);

  const DirectedBounds<Float> exact_pos_inf_rhs =
      rops::ComputeBoundsForNonFinite(Float{1.0}, inf, inf);
  EXPECT_EQ(exact_pos_inf_rhs.down, inf);
  EXPECT_EQ(exact_pos_inf_rhs.up, inf);

  const DirectedBounds<Float> exact_neg_inf =
      rops::ComputeBoundsForNonFinite(-inf, Float{1.0}, -inf);
  EXPECT_EQ(exact_neg_inf.down, -inf);
  EXPECT_EQ(exact_neg_inf.up, -inf);

  const DirectedBounds<Float> nan_no_overflow =
      rops::ComputeBoundsForNonFinite(nan, Float{1.0}, nan);
  EXPECT_TRUE(std::isnan(nan_no_overflow.down));
  EXPECT_TRUE(std::isnan(nan_no_overflow.up));

  const DirectedBounds<Float> nan_guarded =
      rops::ComputeBoundsForNonFinite(Float{1.0}, Float{1.0}, nan);
  EXPECT_TRUE(std::isnan(nan_guarded.down));
  EXPECT_TRUE(std::isnan(nan_guarded.up));
}

TYPED_TEST(ModeFreeRoundingOpsTest,
           ComputeBoundsForNonFiniteDivHandlesOverflowPolesAndNaN) {
  namespace rops = mode_free_rounding_ops_internal;
  using Float = TypeParam;
  using Limits = std::numeric_limits<Float>;
  const Float inf = Limits::infinity();
  const Float max_val = Limits::max();
  const Float nan = Limits::quiet_NaN();

  const DirectedBounds<Float> pos_overflow =
      rops::ComputeBoundsForNonFiniteDiv(max_val, Float{0.5}, inf);
  EXPECT_EQ(pos_overflow.down, max_val);
  EXPECT_EQ(pos_overflow.up, inf);

  const DirectedBounds<Float> neg_overflow =
      rops::ComputeBoundsForNonFiniteDiv(-max_val, Float{0.5}, -inf);
  EXPECT_EQ(neg_overflow.down, -inf);
  EXPECT_EQ(neg_overflow.up, -max_val);

  const DirectedBounds<Float> pos_pole =
      rops::ComputeBoundsForNonFiniteDiv(Float{1.0}, Float{0.0}, inf);
  EXPECT_EQ(pos_pole.down, inf);
  EXPECT_EQ(pos_pole.up, inf);

  const DirectedBounds<Float> neg_pole =
      rops::ComputeBoundsForNonFiniteDiv(Float{1.0}, -Float{0.0}, -inf);
  EXPECT_EQ(neg_pole.down, -inf);
  EXPECT_EQ(neg_pole.up, -inf);

  const DirectedBounds<Float> inf_dividend =
      rops::ComputeBoundsForNonFiniteDiv(inf, Float{2.0}, inf);
  EXPECT_EQ(inf_dividend.down, inf);
  EXPECT_EQ(inf_dividend.up, inf);

  const DirectedBounds<Float> zero_over_zero =
      rops::ComputeBoundsForNonFiniteDiv(Float{0.0}, Float{0.0}, nan);
  EXPECT_TRUE(std::isnan(zero_over_zero.down));
  EXPECT_TRUE(std::isnan(zero_over_zero.up));

  const DirectedBounds<Float> nan_operand =
      rops::ComputeBoundsForNonFiniteDiv(nan, Float{2.0}, nan);
  EXPECT_TRUE(std::isnan(nan_operand.down));
  EXPECT_TRUE(std::isnan(nan_operand.up));
}

TYPED_TEST(ModeFreeRoundingOpsTest, ComputeBoundsForZeroHandlesSignedZeros) {
  namespace rops = mode_free_rounding_ops_internal;
  using Float = TypeParam;
  const Float eta = std::numeric_limits<Float>::denorm_min();

  const DirectedBounds<Float> pos_zero = rops::ComputeBoundsForZero(Float{0.0});
  EXPECT_TRUE(BitExactOrBothNaN(pos_zero.down, Float{0.0}));
  EXPECT_TRUE(BitExactOrBothNaN(pos_zero.up, eta));

  const DirectedBounds<Float> neg_zero =
      rops::ComputeBoundsForZero(-Float{0.0});
  EXPECT_TRUE(BitExactOrBothNaN(neg_zero.down, -eta));
  EXPECT_TRUE(BitExactOrBothNaN(neg_zero.up, -Float{0.0}));
}

TYPED_TEST(ModeFreeRoundingOpsTest,
           NonZeroSignPredicatesHandleSignsZerosAndNaN) {
  namespace rops = mode_free_rounding_ops_internal;
  using Float = TypeParam;
  using Limits = std::numeric_limits<Float>;
  const Float eta = Limits::denorm_min();
  const Float inf = Limits::infinity();
  const Float nan = Limits::quiet_NaN();

  EXPECT_TRUE(rops::NonZeroAndSameSign(Float{1.0}, Float{2.0}));
  EXPECT_TRUE(rops::NonZeroAndSameSign(-Float{1.0}, -Float{2.0}));
  EXPECT_TRUE(rops::NonZeroAndSameSign(eta, eta));
  EXPECT_TRUE(rops::NonZeroAndSameSign(-inf, -eta));
  EXPECT_FALSE(rops::NonZeroAndSameSign(Float{1.0}, -Float{2.0}));
  EXPECT_FALSE(rops::NonZeroAndSameSign(-Float{1.0}, Float{2.0}));
  EXPECT_FALSE(rops::NonZeroAndSameSign(Float{0.0}, Float{1.0}));
  EXPECT_FALSE(rops::NonZeroAndSameSign(-Float{0.0}, -Float{1.0}));
  EXPECT_FALSE(rops::NonZeroAndSameSign(Float{0.0}, Float{0.0}));
  EXPECT_FALSE(rops::NonZeroAndSameSign(-Float{0.0}, -Float{0.0}));
  EXPECT_FALSE(rops::NonZeroAndSameSign(nan, Float{1.0}));
  EXPECT_FALSE(rops::NonZeroAndSameSign(Float{1.0}, nan));
  EXPECT_FALSE(rops::NonZeroAndSameSign(nan, nan));

  EXPECT_TRUE(rops::NonZeroAndOppositeSign(Float{1.0}, -Float{2.0}));
  EXPECT_TRUE(rops::NonZeroAndOppositeSign(-Float{1.0}, Float{2.0}));
  EXPECT_TRUE(rops::NonZeroAndOppositeSign(eta, -eta));
  EXPECT_TRUE(rops::NonZeroAndOppositeSign(inf, -eta));
  EXPECT_FALSE(rops::NonZeroAndOppositeSign(Float{1.0}, Float{2.0}));
  EXPECT_FALSE(rops::NonZeroAndOppositeSign(-Float{1.0}, -Float{2.0}));
  EXPECT_FALSE(rops::NonZeroAndOppositeSign(Float{0.0}, -Float{1.0}));
  EXPECT_FALSE(rops::NonZeroAndOppositeSign(-Float{0.0}, Float{1.0}));
  EXPECT_FALSE(rops::NonZeroAndOppositeSign(Float{0.0}, -Float{0.0}));
  EXPECT_FALSE(rops::NonZeroAndOppositeSign(nan, -Float{1.0}));
  EXPECT_FALSE(rops::NonZeroAndOppositeSign(-Float{1.0}, nan));
  EXPECT_FALSE(rops::NonZeroAndOppositeSign(nan, nan));
}

TYPED_TEST(ModeFreeRoundingOpsTest,
           MatchesHardwareRoundingOnSpecialCartesianGrid) {
  using Float = TypeParam;
  const std::vector<Float> pool = BuildSpecialPool<Float>();

  for (const Float a : pool) {
    EXPECT_TRUE(
        BitExactOrBothNaN(SqrtRoundUp(a), HardwareSqrtOracle(a, FE_UPWARD)))
        << "a = " << static_cast<long double>(a);
    EXPECT_TRUE(
        BitExactOrBothNaN(SqrtRoundDown(a), HardwareSqrtOracle(a, FE_DOWNWARD)))
        << "a = " << static_cast<long double>(a);
    const DirectedBounds<Float> sqrt_b = SqrtRoundBounds(a);
    EXPECT_TRUE(BitExactOrBothNaN(sqrt_b.down, SqrtRoundDown(a)));
    EXPECT_TRUE(BitExactOrBothNaN(sqrt_b.up, SqrtRoundUp(a)));

    for (const Float b : pool) {
      EXPECT_TRUE(BitExactOrBothNaN(AddRoundUp(a, b),
                                    HardwareAddOracle(a, b, FE_UPWARD)));
      EXPECT_TRUE(BitExactOrBothNaN(AddRoundDown(a, b),
                                    HardwareAddOracle(a, b, FE_DOWNWARD)));
      const DirectedBounds<Float> add_b = AddRoundBounds(a, b);
      EXPECT_TRUE(BitExactOrBothNaN(add_b.down, AddRoundDown(a, b)));
      EXPECT_TRUE(BitExactOrBothNaN(add_b.up, AddRoundUp(a, b)));

      EXPECT_TRUE(BitExactOrBothNaN(SubRoundUp(a, b),
                                    HardwareSubOracle(a, b, FE_UPWARD)));
      EXPECT_TRUE(BitExactOrBothNaN(SubRoundDown(a, b),
                                    HardwareSubOracle(a, b, FE_DOWNWARD)));
      const DirectedBounds<Float> sub_b = SubRoundBounds(a, b);
      EXPECT_TRUE(BitExactOrBothNaN(sub_b.down, SubRoundDown(a, b)));
      EXPECT_TRUE(BitExactOrBothNaN(sub_b.up, SubRoundUp(a, b)));

      EXPECT_TRUE(BitExactOrBothNaN(MulRoundUp(a, b),
                                    HardwareMulOracle(a, b, FE_UPWARD)));
      EXPECT_TRUE(BitExactOrBothNaN(MulRoundDown(a, b),
                                    HardwareMulOracle(a, b, FE_DOWNWARD)));
      const DirectedBounds<Float> mul_b = MulRoundBounds(a, b);
      EXPECT_TRUE(BitExactOrBothNaN(mul_b.down, MulRoundDown(a, b)));
      EXPECT_TRUE(BitExactOrBothNaN(mul_b.up, MulRoundUp(a, b)));

      EXPECT_TRUE(BitExactOrBothNaN(DivRoundUp(a, b),
                                    HardwareDivOracle(a, b, FE_UPWARD)));
      EXPECT_TRUE(BitExactOrBothNaN(DivRoundDown(a, b),
                                    HardwareDivOracle(a, b, FE_DOWNWARD)));
      const DirectedBounds<Float> div_b = DivRoundBounds(a, b);
      EXPECT_TRUE(BitExactOrBothNaN(div_b.down, DivRoundDown(a, b)));
      EXPECT_TRUE(BitExactOrBothNaN(div_b.up, DivRoundUp(a, b)));
    }
  }
}

TYPED_TEST(ModeFreeRoundingOpsTest,
           MatchesHardwareRoundingAcrossRandomLogUniformPairs) {
  using Float = TypeParam;
  std::mt19937_64 rng(20240427);
  constexpr size_t kNumPairs = 20'000;

  for (size_t i = 0; i < kNumPairs; ++i) {
    const Float a = SampleLogUniformFinite<Float>(rng);
    const Float b = SampleLogUniformFinite<Float>(rng);

    const DirectedBounds<Float> add_b = AddRoundBounds(a, b);
    EXPECT_TRUE(
        BitExactOrBothNaN(add_b.down, HardwareAddOracle(a, b, FE_DOWNWARD)));
    EXPECT_TRUE(
        BitExactOrBothNaN(add_b.up, HardwareAddOracle(a, b, FE_UPWARD)));
    EXPECT_TRUE(BitExactOrBothNaN(AddRoundDown(a, b), add_b.down));
    EXPECT_TRUE(BitExactOrBothNaN(AddRoundUp(a, b), add_b.up));

    const DirectedBounds<Float> sub_b = SubRoundBounds(a, b);
    EXPECT_TRUE(
        BitExactOrBothNaN(sub_b.down, HardwareSubOracle(a, b, FE_DOWNWARD)));
    EXPECT_TRUE(
        BitExactOrBothNaN(sub_b.up, HardwareSubOracle(a, b, FE_UPWARD)));

    const DirectedBounds<Float> mul_b = MulRoundBounds(a, b);
    EXPECT_TRUE(
        BitExactOrBothNaN(mul_b.down, HardwareMulOracle(a, b, FE_DOWNWARD)));
    EXPECT_TRUE(
        BitExactOrBothNaN(mul_b.up, HardwareMulOracle(a, b, FE_UPWARD)));
    EXPECT_TRUE(BitExactOrBothNaN(MulRoundDown(a, b), mul_b.down));
    EXPECT_TRUE(BitExactOrBothNaN(MulRoundUp(a, b), mul_b.up));

    const DirectedBounds<Float> div_b = DivRoundBounds(a, b);
    EXPECT_TRUE(
        BitExactOrBothNaN(div_b.down, HardwareDivOracle(a, b, FE_DOWNWARD)));
    EXPECT_TRUE(
        BitExactOrBothNaN(div_b.up, HardwareDivOracle(a, b, FE_UPWARD)));
    EXPECT_TRUE(BitExactOrBothNaN(DivRoundDown(a, b), div_b.down));
    EXPECT_TRUE(BitExactOrBothNaN(DivRoundUp(a, b), div_b.up));

    const Float abs_a = std::abs(a);
    const DirectedBounds<Float> sqrt_b = SqrtRoundBounds(abs_a);
    EXPECT_TRUE(
        BitExactOrBothNaN(sqrt_b.down, HardwareSqrtOracle(abs_a, FE_DOWNWARD)));
    EXPECT_TRUE(
        BitExactOrBothNaN(sqrt_b.up, HardwareSqrtOracle(abs_a, FE_UPWARD)));
    EXPECT_TRUE(BitExactOrBothNaN(SqrtRoundDown(abs_a), sqrt_b.down));
    EXPECT_TRUE(BitExactOrBothNaN(SqrtRoundUp(abs_a), sqrt_b.up));
  }
}

}  // namespace
}  // namespace operations_research
