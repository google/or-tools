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

#ifndef ORTOOLS_ALGORITHMS_MODE_FREE_ROUNDING_OPS_H_
#define ORTOOLS_ALGORITHMS_MODE_FREE_ROUNDING_OPS_H_

#include <cmath>
#include <concepts>
#include <limits>
#include <utility>

#include "absl/log/check.h"

namespace operations_research {

// Mode-free, non-AVX-512 IEEE 754-2019 exact directed rounding (`RoundUp` =
// `roundTowardPositive`, `RoundDown` = `roundTowardNegative`) and shared-EFT
// `DirectedBounds` for `+`, `-`, `*`, `/`, and `sqrt` over any binary IEEE 754
// floating-point type `Float` (`float`, `double`, `long double`) whose exponent
// range satisfies `e_max > 3 * P + 1` (where `P = digits`), evaluated purely in
// the default `roundTiesToEven` FPU environment without modifying rounding
// control registers (`fesetround` / `MXCSR`) and without requiring
// `kOrdinalBijectionCompatible<Float>`.
//
// Each operation evaluates `r = fl(a op b)` in `roundTiesToEven` and recovers
// the exact sign (`< 0`, `== 0`, or `> 0`) of the mathematical residual
// `exact - r` via Error-Free Transformations (EFTs):
//   - Addition and subtraction use magnitude-ordered 3-flop `FastTwoSum`
//     (Dekker 1971), avoiding intermediate subtraction overflow near `+-max()`.
//   - Multiplication, division (`a - r * b`), and square root (`x - r * r`) use
//     `std::fma` (Boldo & Muller 2005; Kashiwagi 2014/2024, Sec. 2).
// Whenever the residual is non-zero in the target rounding direction, `r` is
// stepped outward by 1 ULP (`NextUp` / `NextDown`) in `roundTiesToEven` via
// Algorithm 2 of Rump, Zimmermann, Boldo, and Melquiond (2009).
//
// Finite-exponent and IEEE 754-2019 Clause 6.3 edge cases handled uniformly
// across all supported `Float` formats:
//   - Silent residual underflow below `2^(e_min + P + 1)` is eliminated by
//     scaling operands by `2^P` and evaluating `std::fma` in the scaled domain,
//     avoiding subnormal re-rounding.
//   - Division residual overflow (`|r * b| > max()` when `|a| > 0.5 * max()`)
//     cannot occur because `std::fma(-r, b, a)` evaluates the intermediate
//     product with unbounded exponent and precision before adding `a`.
//   - Finite overflows clamp the inward endpoint to `+-max()`, while true
//     `+-infinity` operands and `NaN` propagate unchanged.
//   - Signed zeros follow IEEE 754-2019 Clause 6.3: opposite-sign cancellation
//     under `roundTowardNegative` yields `-0.0`, stepping `-denorm_min()`
//     upward yields `-0.0`, non-zero underflow to `+-0.0` brackets
//     `[+0.0, +denorm_min()]` or `[-denorm_min(), -0.0]`, and
//     `sqrt(-0.0) == -0.0`.
//
// Precondition: the host FPU must evaluate `Float` in its native IEEE 754
// precision without excess-precision double rounding (e.g., SSE2/AVX rather
// than legacy 80-bit x87 for `float`/`double`; see Kashiwagi 2014/2024 Sec. 9).
//
// Formal verification provenance: Flocq ("Floats for Coq"; Boldo & Melquiond
// 2011) is a unified, multi-radix, multi-precision floating-point formalization
// library for the Coq proof assistant (renamed the Rocq Prover), superseding
// the earlier Coq library Pff. The original algorithm papers (1969-2009)
// predate Flocq; mechanized coverage splits by component:
//   - `FastTwoSum` (Dekker 1971): robustness (including gradual underflow,
//     overflow immunity, and non-nearest rounding modes) is formally proved in
//     Coq with Flocq by Boldo, Graillat, and Muller (2017); EFT proofs also
//     appear in Boldo and Melquiond (2017, Ch. 5).
//   - Addition, multiplication, division, and square-root rounding-error
//     properties: representability of correcting terms under gradual underflow
//     was first checked in Coq (pre-Flocq) by Boldo and Daumas (2003), and
//     these error theorems live in Flocq (`src/Prop/Plus_error.v`,
//     `Mult_error.v`, and `Div_sqrt_error.v`) alongside EFT proofs in Boldo and
//     Melquiond (2017, Ch. 5). Boldo and Muller (2005) give analytical
//     (non-mechanized) proofs.
//   - `NextUp` / `NextDown` (Rump, Zimmermann, Boldo, and Melquiond 2009):
//     checked in Coq with Pff (prior to Flocq 2011), not Flocq.
//   - Kashiwagi (2011/2018) surveys existing neighbor-stepping methods, and
//     Kashiwagi (2014/2024; `kv/rdouble-nohwround.hpp`) combines and
//     implements the prior EFT and neighbor-stepping algorithms cited above.
//     Its `kv` implementation departs from IEEE 754-2019 on specific edge
//     cases (Clause 6.3 signed-zero sign bits, subnormal-product
//     under-approximation from single-operand rescaling, and intermediate
//     `r * b` overflow in division). Neither Kashiwagi (2014/2024) nor this
//     header's combined C++ implementation (including `2^P` rescaling and
//     Clause 6.3 signed-zero handling) is formally proved in Flocq.
//
// References (ordered by primary publication year):
//   - T. J. Dekker (1971), "A Floating-Point Technique for Extending the
//     Available Precision", Numerische Mathematik 18(3):224-242.
//     https://doi.org/10.1007/BF01397083
//   - D. E. Knuth (1997), "The Art of Computer Programming, Vol. 2:
//     Seminumerical Algorithms", 3rd ed. (1st ed. 1969), Sec. 4.2.2, Theorem C.
//   - S. Boldo and M. Daumas (2003), "Representable Correcting Terms for
//     Possibly Underflowing Floating Point Operations", Proc. 16th IEEE ARITH,
//     pp. 79-86.
//     https://doi.org/10.1109/ARITH.2003.1207663
//   - S. Boldo and J.-M. Muller (2005), "Some Functions Computable with a
//     Fused-mac", Proc. 17th IEEE ARITH, pp. 52-58.
//     https://doi.org/10.1109/ARITH.2005.40
//   - S. M. Rump, P. Zimmermann, S. Boldo, and G. Melquiond (2009), "Computing
//     Predecessor and Successor in Rounding to Nearest", BIT Numerical
//     Mathematics 49(2):419-431.
//     https://doi.org/10.1007/s10543-009-0218-z
//     https://inria.hal.science/inria-00337537
//   - S. Boldo and G. Melquiond (2011), "Flocq: A Unified Library for Proving
//     Floating-point Algorithms in Coq", Proc. 20th IEEE ARITH, pp. 243-252.
//     https://doi.org/10.1109/ARITH.2011.40
//     https://inria.hal.science/inria-00534854
//     https://flocq.gitlabpages.inria.fr/
//   - M. Kashiwagi (2011, rev. 2018),
//     "IEEE754 浮動小数点数の隣の数を計算する方法のまとめ"
//     [Summary of Methods for Computing Adjacent IEEE 754 Floating-Point
//     Numbers], Waseda University.
//     https://www.kashi.info.waseda.ac.jp/~kashi/lec2018/nad/succ.pdf
//   - M. Kashiwagi (2014, rev. 2024),
//     "最近点丸めによる方向付き丸めのエミュレート"
//     [Emulating Directed Rounding Using Round-to-Nearest; author's English
//     title: "Emulation of Rounded Arithmetic in Rounding to Nearest"], Waseda
//     University (companion presentation: Proc. 43rd Symposium on Numerical
//     Analysis (NAS2014), pp. 124-127, Jun. 2014).
//     https://verifiedby.me/kv/rounding/emu.pdf
//     https://verifiedby.me/kv/rounding/index-e.html
//     https://github.com/mskashi/kv/blob/HEAD/kv/rdouble-nohwround.hpp
//   - S. Boldo, S. Graillat, and J.-M. Muller (2017), "On the Robustness of the
//     2Sum and Fast2Sum Algorithms", ACM Transactions on Mathematical Software
//     44(1), Article 4, pp. 4:1-4:14.
//     https://doi.org/10.1145/3054947
//     https://hal.science/ensl-01310023
//   - S. Boldo and G. Melquiond (2017), "Computer Arithmetic and Formal Proofs:
//     Verifying Floating-point Algorithms with the Coq System", ISTE Press -
//     Elsevier, Ch. 5 (ISBN 978-1-78548-112-3).
//     https://hal.science/hal-01632617
//   - IEEE Computer Society (2019), "IEEE Standard for Floating-Point
//     Arithmetic (IEEE Std 754-2019)", Clauses 5.3.1 and 6.3.
//     https://doi.org/10.1109/IEEESTD.2019.8766229

// Holds simultaneous downward- and upward-rounded bounds `[down, up]` of a
// single floating-point operation, sharing one primary evaluation across both
// endpoints.
template <std::floating_point Float>
struct DirectedBounds {
  Float down;
  Float up;
};

namespace mode_free_rounding_ops_internal {

// Format-derived exact IEEE 754 binary constants for Error-Free Transformations
// and Rump-Zimmermann-Boldo-Melquiond (2009) Algorithm 2 neighbor steps.
//
// Notation below uses `P = std::numeric_limits<Float>::digits`,
// `e_min = min_exponent - 1` (so `min() == 2^e_min` and
// `denorm_min() == 2^(e_min - P + 1)`), and `e_max = max_exponent - 1` (so
// `max() == (2 - 2^(1 - P)) * 2^e_max`). The requirement `e_max > 3 * P + 1`
// ensures `2^(2 * P)` is representable and `2^P`-scaled operands (`<= 2^(3 *
// P)` in multiplication and `< 2^(3 * P + 1)` in division) never overflow; it
// holds for `float` (`127 > 73`), `double` (`1023 > 160`), 80-bit `long double`
// (`16383 > 193`), and `binary128` (`16383 > 340`).
template <std::floating_point Float>
struct ModeFreeRoundingTraits {
  static_assert(std::numeric_limits<Float>::is_iec559 &&
                    std::numeric_limits<Float>::radix == 2 &&
                    std::numeric_limits<Float>::max_exponent - 1 >
                        3 * std::numeric_limits<Float>::digits + 1,
                "Mode-free directed rounding requires an IEEE 754 binary "
                "floating-point type with exponent range > 3 * digits + 1.");

  // Exact power-of-two scale `2^P` (`2^24` for `float`, `2^53` for `double`)
  // and its exact reciprocal `2^-P`, derived from `epsilon() == 2^(1 - P)`.
  static constexpr Float kRescale =
      Float{2.0} / std::numeric_limits<Float>::epsilon();
  static constexpr Float kInvRescale =
      Float{0.5} * std::numeric_limits<Float>::epsilon();

  // Exact threshold `2^(e_min + P + 1)` (`2^-101` for `float`, `2^-968` for
  // `double`). At or above this magnitude, `std::fma` residuals cannot
  // underflow (Kashiwagi 2014/2024, Sec. 4.3) and `kRumpPhi * |c|` remains
  // normal (Rump et al. 2009, Sec. 3).
  static constexpr Float kUnderflowThreshold =
      Float{2.0} * std::numeric_limits<Float>::min() * kRescale;

  // Exact Rump multiplier `2^-P * (1 + 2^(1 - P)) = 2^-P + 2^(1 - 2 * P)`
  // (`2^-24 + 2^-47` for `float`, `2^-53 + 2^-105` for `double`), chosen so
  // `c +- kRumpPhi * |c|` rounds to the adjacent representable value across
  // every normal binade, including powers of two where `ulp` halves downward
  // (Rump et al. 2009, Algorithm 2).
  static constexpr Float kRumpPhi =
      kInvRescale * (Float{1.0} + std::numeric_limits<Float>::epsilon());
};

// Returns the least representable IEEE 754 value strictly greater than finite
// `c` (`nextUp`), evaluated purely in `roundTiesToEven` via Algorithm 2 of
// Rump, Zimmermann, Boldo, and Melquiond (2009) (surveyed in Kashiwagi
// 2011/2018, Sec. 5).
//
// Three magnitude regimes avoid subnormal arithmetic outside the bottom binade:
//   - `|c| >= kUnderflowThreshold`: `kRumpPhi * |c|` is normal and
//     `c + kRumpPhi * |c|` rounds to the exact successor.
//   - `|c| < 2 * min()`: `ulp(c) == denorm_min()`, so `c + denorm_min()` is
//     exact; at `c == -denorm_min()`, `-0.0` is returned so negative products
//     or quotients in `(-denorm_min(), 0)` rounding toward `+infinity` preserve
//     `-0.0` per IEEE 754-2019 Clause 6.3.
//   - `2 * min() <= |c| < kUnderflowThreshold`: scales by `2^P` into the fast
//     normal regime, steps once, and scales back by `2^-P`.
template <std::floating_point Float>
Float NextUp(const Float c) {
  using Traits = ModeFreeRoundingTraits<Float>;
  const Float abs_c = std::abs(c);
  if (abs_c >= Traits::kUnderflowThreshold) {
    return c + (Traits::kRumpPhi * abs_c);
  }
  if (abs_c < Float{2.0} * std::numeric_limits<Float>::min()) {
    constexpr Float kDenormMin = std::numeric_limits<Float>::denorm_min();
    if (c == -kDenormMin) {
      return -Float{0.0};
    }
    return c + kDenormMin;
  }
  const Float scaled = c * Traits::kRescale;
  const Float scaled_next = scaled + (Traits::kRumpPhi * std::abs(scaled));
  return scaled_next * Traits::kInvRescale;
}

// Returns the greatest representable IEEE 754 value strictly less than finite
// `c` (`nextDown`), evaluated purely in `roundTiesToEven` via Algorithm 2 of
// Rump, Zimmermann, Boldo, and Melquiond (2009) (surveyed in Kashiwagi
// 2011/2018, Sec. 5), using the same three magnitude regimes as `NextUp`. At
// `c == +denorm_min()`, `c - denorm_min()` natively yields `+0.0` in
// `roundTiesToEven`, matching IEEE 754-2019 Clause 6.3 for positive products
// and quotients in `(0, +denorm_min())` rounding toward `-infinity`.
template <std::floating_point Float>
Float NextDown(const Float c) {
  using Traits = ModeFreeRoundingTraits<Float>;
  const Float abs_c = std::abs(c);
  if (abs_c >= Traits::kUnderflowThreshold) {
    return c - (Traits::kRumpPhi * abs_c);
  }
  if (abs_c < Float{2.0} * std::numeric_limits<Float>::min()) {
    return c - std::numeric_limits<Float>::denorm_min();
  }
  const Float scaled = c * Traits::kRescale;
  const Float scaled_next = scaled - (Traits::kRumpPhi * std::abs(scaled));
  return scaled_next * Traits::kInvRescale;
}

// Holds the rounded `primary` result and exact `error` term of an Error-Free
// Transformation (`primary + error == exact_value`).
template <std::floating_point Float>
struct ErrorFreePair {
  Float primary;
  Float error;
};

// Computes Dekker's (1971) 3-flop `FastTwoSum` after ordering `|u| >= |v|`,
// returning `primary + error == a + b` across all finite sums.
//
// Ordering `|u| >= |v|` guarantees `|primary - u| <= |v|` and therefore avoids
// the intermediate subtraction overflow that 6-flop Knuth `TwoSum` exhibits on
// finite opposite-sign sums near `+-max()` when `|a| < |b|` (Kashiwagi
// 2014/2024, Sec. 4.1). IEEE 754 gradual underflow prevents `error` from
// underflowing.
template <std::floating_point Float>
ErrorFreePair<Float> FastTwoSumOrdered(const Float a, const Float b) {
  Float u = a;
  Float v = b;
  if (std::abs(u) < std::abs(v)) {
    std::swap(u, v);
  }
  const Float primary = u + v;
  const Float virtual_v = primary - u;
  const Float error = v - virtual_v;
  return {.primary = primary, .error = error};
}

// Computes a value with the exact sign (`< 0`, `== 0`, or `> 0`) of
// `a * b - product`.
//
// Contract: `a`, `b`, and `product = fl(a * b)` must all be finite and
// non-zero.
//
// When `|product| >= kUnderflowThreshold`, `std::fma(a, b, -product)` yields
// the exact residual in a single rounding (Boldo & Muller 2005; Kashiwagi
// 2014/2024, Sec. 2). When `|product| < kUnderflowThreshold`, `product != 0` in
// `roundTiesToEven` implies `|a * b| > 0.5 * denorm_min() = 2^(e_min - P)`, so
// the operand exponents satisfy `e_a + e_b >= e_min - P - 1` and their
// least-significant bit positions satisfy `l_a + l_b >= e_min - 3 * P + 1`.
// Scaling both `a` and `b` by `2^P` lifts `l_a + l_b + 2 * P >= e_min - P + 1`
// (no residual underflow) while keeping `|a * 2^P|, |b * 2^P| <= 2^(3 * P) <
// max()` (guaranteed by `e_max > 3 * P + 1`), so evaluating `std::fma` directly
// in the `2^(2 * P)`-scaled domain avoids subnormal re-rounding.
template <std::floating_point Float>
Float ComputeMulResidual(const Float a, const Float b, const Float product) {
  DCHECK(std::isfinite(a));
  DCHECK(std::isfinite(b));
  DCHECK(std::isfinite(product));
  DCHECK_NE(a, Float{0.0});
  DCHECK_NE(b, Float{0.0});
  DCHECK_NE(product, Float{0.0});
  using Traits = ModeFreeRoundingTraits<Float>;
  if (std::abs(product) < Traits::kUnderflowThreshold) {
    constexpr Float kRescaleSquared = Traits::kRescale * Traits::kRescale;
    return std::fma(a * Traits::kRescale, b * Traits::kRescale,
                    -product * kRescaleSquared);
  }
  return std::fma(a, b, -product);
}

// Computes a value with the exact sign (`< 0`, `== 0`, or `> 0`) of the
// numerator residual `a - quotient * b` (callers combine with `sign(b)` to
// obtain `sign(a / b - quotient)`).
//
// Contract: `a`, `b`, and `quotient = fl(a / b)` must all be finite and
// non-zero.
//
// When `|a| >= kUnderflowThreshold`, both `a` and `quotient * b` are exact
// multiples of `denorm_min()`, so `std::fma(-quotient, b, a)` cannot underflow
// to zero when non-zero; its unbounded intermediate precision also avoids
// overflow even when `|quotient * b| > max()`. When `|a| <
// kUnderflowThreshold`, `quotient != 0` implies `|a / b| > 0.5 * denorm_min()`,
// bounding `|b| < 2^(2 * P + 1)` and `|quotient| <= 2^(2 * P)`. Scaling
// `quotient` and `b` by `2^P` and `a` by `2^(2 * P)` keeps all operands below
// `2^(3 * P + 1) < max()` (by `e_max > 3 * P + 1`) while preventing residual
// underflow.
template <std::floating_point Float>
Float ComputeDivResidual(const Float a, const Float b, const Float quotient) {
  DCHECK(std::isfinite(a));
  DCHECK(std::isfinite(b));
  DCHECK(std::isfinite(quotient));
  DCHECK_NE(a, Float{0.0});
  DCHECK_NE(b, Float{0.0});
  DCHECK_NE(quotient, Float{0.0});
  using Traits = ModeFreeRoundingTraits<Float>;
  if (std::abs(a) < Traits::kUnderflowThreshold) {
    constexpr Float kRescaleSquared = Traits::kRescale * Traits::kRescale;
    return std::fma(-(quotient * Traits::kRescale), b * Traits::kRescale,
                    a * kRescaleSquared);
  }
  return std::fma(-quotient, b, a);
}

// Returns a value with the exact sign (`< 0`, `== 0`, or `> 0`) of
// `x - root * root` for finite `x > 0` and `root = fl(sqrt(x))`.
//
// When `x >= kUnderflowThreshold`, `root * root` is an exact multiple of
// `denorm_min()` and cannot overflow even at `x == max()`, so
// `std::fma(-root, root, x)` preserves the exact sign of `x - root * root`.
// When `x < kUnderflowThreshold`, scaling `x` by `2^(2 * P)` and `root` by
// `2^P` lifts `root_scaled^2` above `kUnderflowThreshold` without residual
// underflow.
template <std::floating_point Float>
Float ComputeSqrtResidual(const Float x, const Float root) {
  DCHECK(std::isfinite(x));
  DCHECK_GT(x, Float{0.0});
  DCHECK(std::isfinite(root));
  DCHECK_GT(root, Float{0.0});
  using Traits = ModeFreeRoundingTraits<Float>;
  if (x < Traits::kUnderflowThreshold) {
    constexpr Float kRescaleSquared = Traits::kRescale * Traits::kRescale;
    const Float root_scaled = root * Traits::kRescale;
    return std::fma(-root_scaled, root_scaled, x * kRescaleSquared);
  }
  return std::fma(-root, root, x);
}

// Computes `[down, up]` directed bounds for a non-finite primary result `r`
// (`+infinity`, `-infinity`, or `NaN`) of an addition, multiplication, or
// non-zero-divisor division of operands `a` and `b`.
//
// Contract: `!std::isfinite(r)`. The five cases are:
//   - `r` is `NaN` (from a `NaN` operand, `(+inf) + (-inf)`, `(+-inf) * 0`,
//     `(+-inf) / (+-inf)`, or a direct caller): returns `[NaN, NaN]`.
//   - At least one of `a`, `b` is non-finite and `r == +infinity` (e.g.,
//     `+inf + 1.0`, `-inf * (-2.0)`, `+inf / 2.0`): exact `+infinity`, returns
//     `[+infinity, +infinity]`.
//   - At least one of `a`, `b` is non-finite and `r == -infinity` (e.g.,
//     `-inf + 1.0`, `+inf * (-2.0)`, `-inf / 2.0`): exact `-infinity`, returns
//     `[-infinity, -infinity]`.
//   - Both `a` and `b` are finite and `r == +infinity` (positive finite
//     overflow, e.g., `max() + max()`, `max() * 2.0`, `max() / 0.5`): clamps
//     the inward bound per IEEE 754-2019 Clause 7.4 (Kashiwagi 2014/2024,
//     Sec. 5), returning `[+max(), +infinity]`.
//   - Both `a` and `b` are finite and `r == -infinity` (negative finite
//     overflow, e.g., `-max() + (-max())`, `-max() * 2.0`, `-max() / 0.5`):
//     clamps the inward bound per Clause 7.4, returning `[-infinity, -max()]`.
template <std::floating_point Float>
inline DirectedBounds<Float> ComputeBoundsForNonFinite(const Float a,
                                                       const Float b,
                                                       const Float r) {
  DCHECK(!std::isfinite(r));
  if (std::isnan(r) || !std::isfinite(a) || !std::isfinite(b)) {
    return {.down = r, .up = r};
  }
  if (r > Float{0.0}) {
    return {.down = std::numeric_limits<Float>::max(), .up = r};
  }
  return {.down = r, .up = -std::numeric_limits<Float>::max()};
}

// Computes `[down, up]` directed bounds for a non-finite division result
// `quotient = a / b` (`+infinity`, `-infinity`, or `NaN`).
//
// Contract: `!std::isfinite(quotient)`. Unlike addition and multiplication,
// division can produce `+-infinity` or `NaN` from finite operands when
// `b == +-0.0`:
//   - Division by zero (`b == +-0.0`, e.g., `1.0 / +0.0` or `0.0 / 0.0`):
//     both operands may be finite, yet the quotient is an exact pole
//     (`+-infinity`, IEEE 754-2019 Clause 7.3) or indeterminate `NaN`, so
//     `quotient` propagates unchanged to both endpoints without clamping.
//   - Otherwise (`b != 0.0`): delegates to `ComputeBoundsForNonFinite`, which
//     clamps finite overflow (`max() / 0.5`) to `+-max()` (Clause 7.4) and
//     propagates infinite or `NaN` operands unchanged.
template <std::floating_point Float>
inline DirectedBounds<Float> ComputeBoundsForNonFiniteDiv(
    const Float a, const Float b, const Float quotient) {
  DCHECK(!std::isfinite(quotient));
  if (b == Float{0.0}) {
    return {.down = quotient, .up = quotient};
  }
  return ComputeBoundsForNonFinite(a, b, quotient);
}

// Computes `[down, up]` directed bounds for a non-zero exact product or
// quotient that underflowed in `roundTiesToEven` to signed zero `zero`.
//
// Contract: `zero` must equal `+0.0` or `-0.0` and represent a strictly
// non-zero exact value whose sign matches `std::signbit(zero)`. Returns
// `[-denorm_min(), -0.0]` when `std::signbit(zero)` is true and
// `[+0.0, +denorm_min()]` otherwise, matching IEEE 754-2019 Clause 6.3.
template <std::floating_point Float>
inline DirectedBounds<Float> ComputeBoundsForZero(const Float zero) {
  DCHECK_EQ(zero, Float{0.0});
  constexpr Float kDenormMin = std::numeric_limits<Float>::denorm_min();
  if (std::signbit(zero)) {
    return {.down = -kDenormMin, .up = zero};
  }
  return {.down = zero, .up = kDenormMin};
}

// Returns true iff both `a` and `b` are non-zero and share the same sign
// (`a > 0 && b > 0` or `a < 0 && b < 0`), returning false if either is zero or
// `NaN` without risking product underflow or overflow.
template <std::floating_point Float>
constexpr bool NonZeroAndSameSign(const Float a, const Float b) {
  return (a > Float{0.0} && b > Float{0.0}) ||
         (a < Float{0.0} && b < Float{0.0});
}

// Returns true iff both `a` and `b` are non-zero and have opposite signs
// (`a < 0 && b > 0` or `a > 0 && b < 0`), returning false if either is zero or
// `NaN` without risking product underflow or overflow.
template <std::floating_point Float>
constexpr bool NonZeroAndOppositeSign(const Float a, const Float b) {
  return (a < Float{0.0} && b > Float{0.0}) ||
         (a > Float{0.0} && b < Float{0.0});
}

}  // namespace mode_free_rounding_ops_internal

// Returns `a + b` rounded toward `+infinity` (`IEEE 754 roundTowardPositive`)
// without modifying the FPU rounding mode. Clamps negative finite overflow to
// `-max()` while propagating true `+-infinity` operands and `NaN`.
template <std::floating_point Float>
Float AddRoundUp(const Float a, const Float b) {
  namespace rops = mode_free_rounding_ops_internal;
  const Float r = a + b;
  if (!std::isfinite(r)) {
    return rops::ComputeBoundsForNonFinite(a, b, r).up;
  }
  const rops::ErrorFreePair<Float> sum = rops::FastTwoSumOrdered(a, b);
  if (sum.error > Float{0.0}) {
    return rops::NextUp(sum.primary);
  }
  return sum.primary;
}

// Returns `a + b` rounded toward `-infinity` (`IEEE 754 roundTowardNegative`)
// without modifying the FPU rounding mode. Clamps positive finite overflow to
// `+max()` and preserves IEEE 754-2019 Clause 6.3 `-0.0` on exact opposite-sign
// cancellations.
template <std::floating_point Float>
Float AddRoundDown(const Float a, const Float b) {
  namespace rops = mode_free_rounding_ops_internal;
  const Float r = a + b;
  if (!std::isfinite(r)) {
    return rops::ComputeBoundsForNonFinite(a, b, r).down;
  }
  const rops::ErrorFreePair<Float> sum = rops::FastTwoSumOrdered(a, b);
  if (sum.error < Float{0.0}) {
    return rops::NextDown(sum.primary);
  }
  if (sum.primary == Float{0.0}) {
    return (std::signbit(a) || std::signbit(b)) ? -Float{0.0} : Float{0.0};
  }
  return sum.primary;
}

// Returns `a - b` rounded toward `+infinity` (`IEEE 754 roundTowardPositive`)
// without modifying the FPU rounding mode, delegating to `AddRoundUp(a, -b)`
// because IEEE 754 negation is exact.
template <std::floating_point Float>
Float SubRoundUp(const Float a, const Float b) {
  return AddRoundUp(a, -b);
}

// Returns `a - b` rounded toward `-infinity` (`IEEE 754 roundTowardNegative`)
// without modifying the FPU rounding mode, delegating to `AddRoundDown(a, -b)`
// because IEEE 754 negation is exact.
template <std::floating_point Float>
Float SubRoundDown(const Float a, const Float b) {
  return AddRoundDown(a, -b);
}

// Returns `a * b` rounded toward `+infinity` (`IEEE 754 roundTowardPositive`)
// without modifying the FPU rounding mode. Clamps negative finite overflow to
// `-max()` and preserves IEEE 754-2019 Clause 6.3 signed zeros on exact zeros
// and subnormal underflow.
template <std::floating_point Float>
Float MulRoundUp(const Float a, const Float b) {
  namespace rops = mode_free_rounding_ops_internal;
  const Float r = a * b;
  if (!std::isfinite(r)) {
    return rops::ComputeBoundsForNonFinite(a, b, r).up;
  }
  if (a == Float{0.0} || b == Float{0.0}) {
    return r;
  }
  if (r == Float{0.0}) {
    return rops::ComputeBoundsForZero(r).up;
  }
  if (rops::ComputeMulResidual(a, b, r) > Float{0.0}) {
    return rops::NextUp(r);
  }
  return r;
}

// Returns `a * b` rounded toward `-infinity` (`IEEE 754 roundTowardNegative`)
// without modifying the FPU rounding mode. Clamps positive finite overflow to
// `+max()` and preserves IEEE 754-2019 Clause 6.3 signed zeros on exact zeros
// and subnormal underflow.
template <std::floating_point Float>
Float MulRoundDown(const Float a, const Float b) {
  namespace rops = mode_free_rounding_ops_internal;
  const Float r = a * b;
  if (!std::isfinite(r)) {
    return rops::ComputeBoundsForNonFinite(a, b, r).down;
  }
  if (a == Float{0.0} || b == Float{0.0}) {
    return r;
  }
  if (r == Float{0.0}) {
    return rops::ComputeBoundsForZero(r).down;
  }
  if (rops::ComputeMulResidual(a, b, r) < Float{0.0}) {
    return rops::NextDown(r);
  }
  return r;
}

// Returns `a / b` rounded toward `+infinity` (`IEEE 754 roundTowardPositive`)
// without modifying the FPU rounding mode. Determines whether `r = fl(a / b)`
// under-approximates `a / b` from `sign(a / b - r) == sign((a - r * b) / b)`,
// clamping finite negative overflow to `-max()` and preserving signed zeros.
template <std::floating_point Float>
Float DivRoundUp(const Float a, const Float b) {
  namespace rops = mode_free_rounding_ops_internal;
  const Float r = a / b;
  if (!std::isfinite(r)) {
    return rops::ComputeBoundsForNonFiniteDiv(a, b, r).up;
  }
  if (a == Float{0.0} || std::isinf(b)) {
    return r;
  }
  if (r == Float{0.0}) {
    return rops::ComputeBoundsForZero(r).up;
  }
  const Float diff = rops::ComputeDivResidual(a, b, r);
  const bool quotient_is_too_small = rops::NonZeroAndSameSign(diff, b);
  if (quotient_is_too_small) {
    return rops::NextUp(r);
  }
  return r;
}

// Returns `a / b` rounded toward `-infinity` (`IEEE 754 roundTowardNegative`)
// without modifying the FPU rounding mode. Determines whether `r = fl(a / b)`
// over-approximates `a / b` from `sign(a / b - r) == sign((a - r * b) / b)`,
// clamping finite positive overflow to `+max()` and preserving signed zeros.
template <std::floating_point Float>
Float DivRoundDown(const Float a, const Float b) {
  namespace rops = mode_free_rounding_ops_internal;
  const Float r = a / b;
  if (!std::isfinite(r)) {
    return rops::ComputeBoundsForNonFiniteDiv(a, b, r).down;
  }
  if (a == Float{0.0} || std::isinf(b)) {
    return r;
  }
  if (r == Float{0.0}) {
    return rops::ComputeBoundsForZero(r).down;
  }
  const Float diff = rops::ComputeDivResidual(a, b, r);
  const bool quotient_is_too_large = rops::NonZeroAndOppositeSign(diff, b);
  if (quotient_is_too_large) {
    return rops::NextDown(r);
  }
  return r;
}

// Returns `sqrt(x)` rounded toward `+infinity` (`IEEE 754 roundTowardPositive`)
// without modifying the FPU rounding mode, preserving `sqrt(-0.0) == -0.0`.
template <std::floating_point Float>
Float SqrtRoundUp(const Float x) {
  namespace rops = mode_free_rounding_ops_internal;
  const Float r = std::sqrt(x);
  if (!std::isfinite(r) || r == Float{0.0}) {
    return r;
  }
  if (rops::ComputeSqrtResidual(x, r) > Float{0.0}) {
    return rops::NextUp(r);
  }
  return r;
}

// Returns `sqrt(x)` rounded toward `-infinity` (`IEEE 754 roundTowardNegative`)
// without modifying the FPU rounding mode, preserving `sqrt(-0.0) == -0.0`.
template <std::floating_point Float>
Float SqrtRoundDown(const Float x) {
  namespace rops = mode_free_rounding_ops_internal;
  const Float r = std::sqrt(x);
  if (!std::isfinite(r) || r == Float{0.0}) {
    return r;
  }
  if (rops::ComputeSqrtResidual(x, r) < Float{0.0}) {
    return rops::NextDown(r);
  }
  return r;
}

// Returns exact IEEE 754 `[AddRoundDown(a, b), AddRoundUp(a, b)]` using a
// single `FastTwoSum` evaluation.
template <std::floating_point Float>
DirectedBounds<Float> AddRoundBounds(const Float a, const Float b) {
  namespace rops = mode_free_rounding_ops_internal;
  const Float r = a + b;
  if (!std::isfinite(r)) {
    return rops::ComputeBoundsForNonFinite(a, b, r);
  }
  const rops::ErrorFreePair<Float> sum = rops::FastTwoSumOrdered(a, b);
  if (sum.error > Float{0.0}) {
    return {.down = sum.primary, .up = rops::NextUp(sum.primary)};
  }
  if (sum.error < Float{0.0}) {
    return {.down = rops::NextDown(sum.primary), .up = sum.primary};
  }
  if (sum.primary == Float{0.0}) {
    const Float down_zero =
        (std::signbit(a) || std::signbit(b)) ? -Float{0.0} : Float{0.0};
    return {.down = down_zero, .up = sum.primary};
  }
  return {.down = sum.primary, .up = sum.primary};
}

// Returns exact IEEE 754 `[SubRoundDown(a, b), SubRoundUp(a, b)]` using a
// single `FastTwoSum` evaluation.
template <std::floating_point Float>
DirectedBounds<Float> SubRoundBounds(const Float a, const Float b) {
  return AddRoundBounds(a, -b);
}

// Returns exact IEEE 754 `[MulRoundDown(a, b), MulRoundUp(a, b)]` using a
// single `std::fma` residual evaluation.
template <std::floating_point Float>
DirectedBounds<Float> MulRoundBounds(const Float a, const Float b) {
  namespace rops = mode_free_rounding_ops_internal;
  const Float r = a * b;
  if (!std::isfinite(r)) {
    return rops::ComputeBoundsForNonFinite(a, b, r);
  }
  if (a == Float{0.0} || b == Float{0.0}) {
    return {.down = r, .up = r};
  }
  if (r == Float{0.0}) {
    return rops::ComputeBoundsForZero(r);
  }
  const Float err = rops::ComputeMulResidual(a, b, r);
  if (err > Float{0.0}) {
    return {.down = r, .up = rops::NextUp(r)};
  }
  if (err < Float{0.0}) {
    return {.down = rops::NextDown(r), .up = r};
  }
  return {.down = r, .up = r};
}

// Returns exact IEEE 754 `[DivRoundDown(a, b), DivRoundUp(a, b)]` using a
// single hardware division and a single `std::fma` residual evaluation.
template <std::floating_point Float>
DirectedBounds<Float> DivRoundBounds(const Float a, const Float b) {
  namespace rops = mode_free_rounding_ops_internal;
  const Float r = a / b;
  if (!std::isfinite(r)) {
    return rops::ComputeBoundsForNonFiniteDiv(a, b, r);
  }
  if (a == Float{0.0} || std::isinf(b)) {
    return {.down = r, .up = r};
  }
  if (r == Float{0.0}) {
    return rops::ComputeBoundsForZero(r);
  }
  const Float diff = rops::ComputeDivResidual(a, b, r);
  const bool quotient_is_too_small = rops::NonZeroAndSameSign(diff, b);
  if (quotient_is_too_small) {
    return {.down = r, .up = rops::NextUp(r)};
  }
  const bool quotient_is_too_large = rops::NonZeroAndOppositeSign(diff, b);
  if (quotient_is_too_large) {
    return {.down = rops::NextDown(r), .up = r};
  }
  return {.down = r, .up = r};
}

// Returns exact IEEE 754 `[SqrtRoundDown(x), SqrtRoundUp(x)]` using a single
// hardware `std::sqrt` and a single `std::fma` residual evaluation.
template <std::floating_point Float>
DirectedBounds<Float> SqrtRoundBounds(const Float x) {
  namespace rops = mode_free_rounding_ops_internal;
  const Float r = std::sqrt(x);
  if (!std::isfinite(r) || r == Float{0.0}) {
    return {.down = r, .up = r};
  }
  const Float diff = rops::ComputeSqrtResidual(x, r);
  if (diff > Float{0.0}) {
    return {.down = r, .up = rops::NextUp(r)};
  }
  if (diff < Float{0.0}) {
    return {.down = rops::NextDown(r), .up = r};
  }
  return {.down = r, .up = r};
}

}  // namespace operations_research

#endif  // ORTOOLS_ALGORITHMS_MODE_FREE_ROUNDING_OPS_H_
