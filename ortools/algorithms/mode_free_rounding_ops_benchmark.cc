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

// Benchmark Results (`-c opt --copt=-mfma` and default `-c opt` SSE2, AMD Rome
// 64-core, 12 interleaved repetitions, mean CPU time in ns):
//
// Single-op columns (operands in `[0.5, 4.0]` with alternating signs):
// - `Nat`: Native `roundTiesToEven` hardware op (`-mfma`).
// - `UpF` / `DnF`: `*RoundUp` / `*RoundDown` (`-mfma`).
// - `BndF` / `BndS`: `*RoundBounds` under `-mfma` / default SSE2 (`libm fma`).
// - `FeUp` / `FeBnd`: `std::fesetround` single-direction / `[down, up]`.
// - `FeU/Up` / `FeB/Bd`: Speedup `FeUp / UpF` and `FeBnd / BndF`.
//
// Op  |Typ| Nat | UpF | DnF |BndF |BndS |FeUp | FeBnd |FeU/Up|FeB/Bd
// ----+---+-----+-----+-----+-----+-----+-----+-------+------+------
// Add |f32| 0.62| 1.96| 1.98| 2.67| 2.65| 21.1|  162.0| 10.77| 60.67
// Sub |f32| 0.61| 1.94| 2.31| 2.65| 2.66| 21.1|  163.0| 10.88| 61.51
// Mul |f32| 0.78| 3.63| 3.56| 4.64|10.10| 21.1|  162.0|  5.81| 34.91
// Div |f32| 0.90| 2.80| 2.77| 3.61| 6.39| 21.1|  164.0|  7.54| 45.43
// Sqrt|f32| 1.40| 2.47| 2.47| 3.03| 6.57| 21.6|  164.0|  8.74| 54.13
// Add |f64| 0.61| 1.99| 2.03| 3.85| 3.86| 21.1|  160.0| 10.60| 41.56
// Sub |f64| 0.68| 2.03| 1.96| 3.85| 3.93| 21.1|  161.0| 10.39| 41.82
// Mul |f64| 0.63| 3.67| 3.53| 6.55|10.60| 21.1|  161.0|  5.75| 24.58
// Div |f64| 1.28| 3.16| 3.41| 5.87| 9.87| 21.2|  163.0|  6.71| 27.77
// Sqrt|f64| 2.24| 2.69| 2.68| 3.09| 6.65| 21.6|  166.0|  8.03| 53.72
//
// 16-term outward-rounded dot product on `[0.5, 2.0]` (mean CPU time in ns):
//
// Typ | Fenv | SepF  | BndF | SepS  | BndS  | SepF/BndF | Fenv/BndF
// ----+------+-------+------+-------+-------+-----------+----------
// f32 | 76.2 | 134.0 | 96.8 | 225.0 | 143.0 |      1.38 |      0.79
// f64 | 76.9 | 158.0 | 98.5 | 222.0 | 139.0 |      1.60 |      0.78

#include <array>
#include <cfenv>  // NOLINT(build/c++11): hardware fesetround benchmark baseline.
#include <cmath>
#include <cstddef>
#include <random>

#include "absl/base/attributes.h"
#include "benchmark/benchmark.h"
#include "ortools/algorithms/mode_free_rounding_ops.h"

namespace operations_research {
namespace {

// Arithmetic operations benchmarked for directed rounding.
enum class OpKind { kAdd, kSub, kMul, kDiv, kSqrt };

// Single-direction rounding methods benchmarked against `roundTiesToEven`.
enum class SingleMethod {
  kNative,
  kRoundUp,
  kRoundDown,
  kFesetroundUp,
};

// Simultaneous `[down, up]` interval rounding methods.
enum class BoundsMethod {
  kRoundBounds,
  kFesetroundBounds,
};

// Evaluates operation `kOp` on `a` (and `b` for binary ops) in the default
// `roundTiesToEven` rounding mode.
template <typename Float, OpKind kOp>
ABSL_ATTRIBUTE_ALWAYS_INLINE Float EvalNative(const Float a, const Float b) {
  if constexpr (kOp == OpKind::kAdd) {
    return a + b;
  } else if constexpr (kOp == OpKind::kSub) {
    return a - b;
  } else if constexpr (kOp == OpKind::kMul) {
    return a * b;
  } else if constexpr (kOp == OpKind::kDiv) {
    return a / b;
  } else {
    return std::sqrt(a);
  }
}

// Evaluates operation `kOp` on `a` (and `b` for binary ops) rounded toward
// `+infinity` via `mode_free_rounding_ops.h`.
template <typename Float, OpKind kOp>
ABSL_ATTRIBUTE_ALWAYS_INLINE Float EvalRoundUp(const Float a, const Float b) {
  if constexpr (kOp == OpKind::kAdd) {
    return AddRoundUp(a, b);
  } else if constexpr (kOp == OpKind::kSub) {
    return SubRoundUp(a, b);
  } else if constexpr (kOp == OpKind::kMul) {
    return MulRoundUp(a, b);
  } else if constexpr (kOp == OpKind::kDiv) {
    return DivRoundUp(a, b);
  } else {
    return SqrtRoundUp(a);
  }
}

// Evaluates operation `kOp` on `a` (and `b` for binary ops) rounded toward
// `-infinity` via `mode_free_rounding_ops.h`.
template <typename Float, OpKind kOp>
ABSL_ATTRIBUTE_ALWAYS_INLINE Float EvalRoundDown(const Float a, const Float b) {
  if constexpr (kOp == OpKind::kAdd) {
    return AddRoundDown(a, b);
  } else if constexpr (kOp == OpKind::kSub) {
    return SubRoundDown(a, b);
  } else if constexpr (kOp == OpKind::kMul) {
    return MulRoundDown(a, b);
  } else if constexpr (kOp == OpKind::kDiv) {
    return DivRoundDown(a, b);
  } else {
    return SqrtRoundDown(a);
  }
}

// Evaluates simultaneous `[down, up]` directed bounds for operation `kOp` on
// `a` (and `b` for binary ops) via `mode_free_rounding_ops.h`.
template <typename Float, OpKind kOp>
ABSL_ATTRIBUTE_ALWAYS_INLINE DirectedBounds<Float> EvalRoundBounds(
    const Float a, const Float b) {
  if constexpr (kOp == OpKind::kAdd) {
    return AddRoundBounds(a, b);
  } else if constexpr (kOp == OpKind::kSub) {
    return SubRoundBounds(a, b);
  } else if constexpr (kOp == OpKind::kMul) {
    return MulRoundBounds(a, b);
  } else if constexpr (kOp == OpKind::kDiv) {
    return DivRoundBounds(a, b);
  } else {
    return SqrtRoundBounds(a);
  }
}

// Evaluates operation `kOp` on `a` (and `b` for binary ops) under hardware
// rounding `mode` behind `noinline` and `volatile` barriers so the compiler
// cannot CSE or reorder arithmetic across `std::fesetround`.
template <typename Float, OpKind kOp>
ABSL_ATTRIBUTE_NOINLINE Float EvalHardwareMode(const Float a, const Float b,
                                               const int mode) {
  std::fesetround(mode);
  volatile Float va = a;
  volatile Float vb = b;
  volatile Float vr = Float{0.0};
  if constexpr (kOp == OpKind::kAdd) {
    vr = va + vb;
  } else if constexpr (kOp == OpKind::kSub) {
    vr = va - vb;
  } else if constexpr (kOp == OpKind::kMul) {
    vr = va * vb;
  } else if constexpr (kOp == OpKind::kDiv) {
    vr = va / vb;
  } else {
    vr = std::sqrt(va);
  }
  return vr;
}

// Evaluates upward-rounded `kOp` on `a` (and `b` for binary ops) via
// `std::fesetround(FE_UPWARD)` and restores `FE_TONEAREST`.
template <typename Float, OpKind kOp>
ABSL_ATTRIBUTE_NOINLINE Float EvalFesetroundUp(const Float a, const Float b) {
  const Float up = EvalHardwareMode<Float, kOp>(a, b, FE_UPWARD);
  std::fesetround(FE_TONEAREST);
  return up;
}

// Evaluates `[down, up]` directed bounds for `kOp` on `a` (and `b` for binary
// ops) via `std::fesetround` and restores `FE_TONEAREST`.
template <typename Float, OpKind kOp>
ABSL_ATTRIBUTE_NOINLINE DirectedBounds<Float> EvalFesetroundBounds(
    const Float a, const Float b) {
  const Float down = EvalHardwareMode<Float, kOp>(a, b, FE_DOWNWARD);
  const Float up = EvalHardwareMode<Float, kOp>(a, b, FE_UPWARD);
  std::fesetround(FE_TONEAREST);
  return {.down = down, .up = up};
}

constexpr size_t kPoolLen = 1024;

// Holds deterministic operand pairs `(a[i], b[i])` for microbenchmarking.
template <typename Float>
struct OperandPool {
  std::array<Float, kPoolLen> a;
  std::array<Float, kPoolLen> b;
};

// Builds `kPoolLen` deterministic normal operand pairs with magnitudes in
// `[0.5, 4.0]` and alternating signs.
template <typename Float>
OperandPool<Float> BuildNormalPool() {
  OperandPool<Float> pool{};
  std::mt19937_64 rng(20240427);
  std::uniform_real_distribution<Float> dist(Float{0.5}, Float{4.0});
  for (size_t i = 0; i < kPoolLen; ++i) {
    const Float sign_a = (i & 1u) == 0u ? Float{1.0} : -Float{1.0};
    const Float sign_b = (i & 2u) == 0u ? Float{1.0} : -Float{1.0};
    pool.a[i] = dist(rng) * sign_a;
    pool.b[i] = dist(rng) * sign_b;
  }
  return pool;
}

// Benchmarks single-direction operation `kOp` using `kMethod` on `Float`
// operands from `BuildNormalPool` under Google Benchmark `state`.
template <typename Float, OpKind kOp, SingleMethod kMethod>
void BM_SingleOp(benchmark::State& state) {
  const OperandPool<Float> pool = BuildNormalPool<Float>();
  size_t idx = 0;
  for (const auto _ : state) {
    Float a = kOp == OpKind::kSqrt ? std::abs(pool.a[idx]) : pool.a[idx];
    Float b = pool.b[idx];
    idx = (idx + 1) & (kPoolLen - 1);
    benchmark::DoNotOptimize(a);
    benchmark::DoNotOptimize(b);
    Float res = Float{0.0};
    if constexpr (kMethod == SingleMethod::kNative) {
      res = EvalNative<Float, kOp>(a, b);
    } else if constexpr (kMethod == SingleMethod::kRoundUp) {
      res = EvalRoundUp<Float, kOp>(a, b);
    } else if constexpr (kMethod == SingleMethod::kRoundDown) {
      res = EvalRoundDown<Float, kOp>(a, b);
    } else {
      res = EvalFesetroundUp<Float, kOp>(a, b);
    }
    benchmark::DoNotOptimize(res);
  }
}

// Benchmarks simultaneous `[down, up]` directed bounds for operation `kOp`
// using `kMethod` on `Float` operands from `BuildNormalPool` under Google
// Benchmark `state`.
template <typename Float, OpKind kOp, BoundsMethod kMethod>
void BM_BoundsOp(benchmark::State& state) {
  const OperandPool<Float> pool = BuildNormalPool<Float>();
  size_t idx = 0;
  for (const auto _ : state) {
    Float a = kOp == OpKind::kSqrt ? std::abs(pool.a[idx]) : pool.a[idx];
    Float b = pool.b[idx];
    idx = (idx + 1) & (kPoolLen - 1);
    benchmark::DoNotOptimize(a);
    benchmark::DoNotOptimize(b);
    DirectedBounds<Float> res{};
    if constexpr (kMethod == BoundsMethod::kRoundBounds) {
      res = EvalRoundBounds<Float, kOp>(a, b);
    } else {
      res = EvalFesetroundBounds<Float, kOp>(a, b);
    }
    benchmark::DoNotOptimize(res);
  }
}

constexpr size_t kDotDim = 16;

// Variants of a 16-term outward-rounded dot product on positive inputs.
enum class Dot16Method {
  kFesetroundAmortized,
  kModeFreeSeparate,
  kModeFreeBounds,
};

// Evaluates a 16-term outward-rounded dot product of positive vectors `x` and
// `y` using amortized `std::fesetround` (2 mode switches + 1 restore).
template <typename Float>
ABSL_ATTRIBUTE_NOINLINE DirectedBounds<Float> Dot16Fesetround(
    const std::array<Float, kDotDim>& x, const std::array<Float, kDotDim>& y) {
  std::fesetround(FE_DOWNWARD);
  volatile Float down = Float{0.0};
  for (size_t k = 0; k < kDotDim; ++k) {
    volatile Float xk = x[k];
    volatile Float yk = y[k];
    const Float prod = xk * yk;
    down = down + prod;
  }
  std::fesetround(FE_UPWARD);
  volatile Float up = Float{0.0};
  for (size_t k = 0; k < kDotDim; ++k) {
    volatile Float xk = x[k];
    volatile Float yk = y[k];
    const Float prod = xk * yk;
    up = up + prod;
  }
  std::fesetround(FE_TONEAREST);
  return {.down = down, .up = up};
}

// Evaluates a 16-term outward-rounded dot product of positive vectors `x` and
// `y` via separate `MulRoundDown` / `MulRoundUp` and `AddRoundDown` /
// `AddRoundUp` calls.
template <typename Float>
ABSL_ATTRIBUTE_ALWAYS_INLINE DirectedBounds<Float> Dot16ModeFreeSeparate(
    const std::array<Float, kDotDim>& x, const std::array<Float, kDotDim>& y) {
  Float down = Float{0.0};
  Float up = Float{0.0};
  for (size_t k = 0; k < kDotDim; ++k) {
    down = AddRoundDown(down, MulRoundDown(x[k], y[k]));
    up = AddRoundUp(up, MulRoundUp(x[k], y[k]));
  }
  return {.down = down, .up = up};
}

// Evaluates a 16-term outward-rounded dot product of positive vectors `x` and
// `y` sharing a single `MulRoundBounds` evaluation per term.
template <typename Float>
ABSL_ATTRIBUTE_ALWAYS_INLINE DirectedBounds<Float> Dot16ModeFreeBounds(
    const std::array<Float, kDotDim>& x, const std::array<Float, kDotDim>& y) {
  Float down = Float{0.0};
  Float up = Float{0.0};
  for (size_t k = 0; k < kDotDim; ++k) {
    const DirectedBounds<Float> prod = MulRoundBounds(x[k], y[k]);
    down = AddRoundDown(down, prod.down);
    up = AddRoundUp(up, prod.up);
  }
  return {.down = down, .up = up};
}

// Benchmarks a 16-term outward-rounded dot product using `kMethod` on `Float`
// inputs under Google Benchmark `state`.
template <typename Float, Dot16Method kMethod>
void BM_Dot16(benchmark::State& state) {
  std::mt19937_64 rng(20261126);
  std::uniform_real_distribution<Float> dist(Float{0.5}, Float{2.0});
  std::array<Float, kDotDim> x{};
  std::array<Float, kDotDim> y{};
  for (size_t k = 0; k < kDotDim; ++k) {
    x[k] = dist(rng);
    y[k] = dist(rng);
  }
  for (const auto _ : state) {
    benchmark::DoNotOptimize(x);
    benchmark::DoNotOptimize(y);
    DirectedBounds<Float> res{};
    if constexpr (kMethod == Dot16Method::kFesetroundAmortized) {
      res = Dot16Fesetround(x, y);
    } else if constexpr (kMethod == Dot16Method::kModeFreeSeparate) {
      res = Dot16ModeFreeSeparate(x, y);
    } else {
      res = Dot16ModeFreeBounds(x, y);
    }
    benchmark::DoNotOptimize(res);
  }
}

#define REGISTER_OP_BENCHMARKS(FloatType, OpEnum)                         \
  BENCHMARK(BM_SingleOp<FloatType, OpEnum, SingleMethod::kNative>);       \
  BENCHMARK(BM_SingleOp<FloatType, OpEnum, SingleMethod::kRoundUp>);      \
  BENCHMARK(BM_SingleOp<FloatType, OpEnum, SingleMethod::kRoundDown>);    \
  BENCHMARK(BM_SingleOp<FloatType, OpEnum, SingleMethod::kFesetroundUp>); \
  BENCHMARK(BM_BoundsOp<FloatType, OpEnum, BoundsMethod::kRoundBounds>);  \
  BENCHMARK(BM_BoundsOp<FloatType, OpEnum, BoundsMethod::kFesetroundBounds>)

REGISTER_OP_BENCHMARKS(float, OpKind::kAdd);
REGISTER_OP_BENCHMARKS(float, OpKind::kSub);
REGISTER_OP_BENCHMARKS(float, OpKind::kMul);
REGISTER_OP_BENCHMARKS(float, OpKind::kDiv);
REGISTER_OP_BENCHMARKS(float, OpKind::kSqrt);

REGISTER_OP_BENCHMARKS(double, OpKind::kAdd);
REGISTER_OP_BENCHMARKS(double, OpKind::kSub);
REGISTER_OP_BENCHMARKS(double, OpKind::kMul);
REGISTER_OP_BENCHMARKS(double, OpKind::kDiv);
REGISTER_OP_BENCHMARKS(double, OpKind::kSqrt);

BENCHMARK(BM_Dot16<float, Dot16Method::kFesetroundAmortized>);
BENCHMARK(BM_Dot16<float, Dot16Method::kModeFreeSeparate>);
BENCHMARK(BM_Dot16<float, Dot16Method::kModeFreeBounds>);

BENCHMARK(BM_Dot16<double, Dot16Method::kFesetroundAmortized>);
BENCHMARK(BM_Dot16<double, Dot16Method::kModeFreeSeparate>);
BENCHMARK(BM_Dot16<double, Dot16Method::kModeFreeBounds>);

#undef REGISTER_OP_BENCHMARKS

}  // namespace
}  // namespace operations_research
