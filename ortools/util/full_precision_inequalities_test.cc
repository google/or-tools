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

#include "ortools/util/full_precision_inequalities.h"

#include <algorithm>
#include <cmath>
#include <compare>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

#include "absl/types/span.h"
#include "gtest/gtest.h"

namespace operations_research {
namespace {

constexpr double kInf = std::numeric_limits<double>::infinity();

std::vector<double> Negate(const std::vector<double>& v) {
  std::vector<double> negated;
  negated.reserve(v.size());
  for (const double x : v) {
    negated.push_back(-x);
  }
  return negated;
}

struct ComputeSumSignTestCase {
  std::vector<double> v;
  std::strong_ordering expected_sign;
};

using ComputeSumSignTest = testing::TestWithParam<ComputeSumSignTestCase>;

TEST_P(ComputeSumSignTest, Pos) {
  const auto& param = GetParam();
  EXPECT_EQ(TightSumOf<double>(param.v) <=> 0.0, param.expected_sign);
}

TEST_P(ComputeSumSignTest, Neg) {
  const auto& param = GetParam();
  // See https://en.cppreference.com/cpp/utility/compare/strong_ordering for the
  // definition of <=>.
  const std::strong_ordering opposite_sign = 0 <=> param.expected_sign;
  EXPECT_EQ(TightSumOf<double>(Negate(param.v)) <=> 0.0, opposite_sign);
}

INSTANTIATE_TEST_SUITE_P(
    Values, ComputeSumSignTest,
    testing::Values(
        ComputeSumSignTestCase{.v = {},
                               .expected_sign = std::strong_ordering::equal},
        ComputeSumSignTestCase{.v = {0.0},
                               .expected_sign = std::strong_ordering::equal},
        ComputeSumSignTestCase{.v = {-0.0},
                               .expected_sign = std::strong_ordering::equal},
        ComputeSumSignTestCase{.v = {1.0},
                               .expected_sign = std::strong_ordering::greater},
        ComputeSumSignTestCase{.v = {1e-308},
                               .expected_sign = std::strong_ordering::greater},
        ComputeSumSignTestCase{.v = {1.0, 2.0, -3.0},
                               .expected_sign = std::strong_ordering::equal},
        ComputeSumSignTestCase{.v = {1.0, 2.0, -2.9},
                               .expected_sign = std::strong_ordering::greater},
        ComputeSumSignTestCase{.v = {1.0, 2.0, -3.1},
                               .expected_sign = std::strong_ordering::less},
        ComputeSumSignTestCase{.v = {1e16, 1.0, -1e16},
                               .expected_sign = std::strong_ordering::greater},
        ComputeSumSignTestCase{.v = {1e16, -1.0, -1e16},
                               .expected_sign = std::strong_ordering::less},
        ComputeSumSignTestCase{.v = {1e16, 1e-16, -1e16},
                               .expected_sign = std::strong_ordering::greater},
        ComputeSumSignTestCase{.v = {1e16, -1e-16, -1e16},
                               .expected_sign = std::strong_ordering::less},
        ComputeSumSignTestCase{.v = {1e100, 1e-100, -1e100},
                               .expected_sign = std::strong_ordering::greater},
        ComputeSumSignTestCase{.v = {1e100, -1e-100, -1e100},
                               .expected_sign = std::strong_ordering::less},
        ComputeSumSignTestCase{.v = {1e100, 1.0, -1.0, -1e100},
                               .expected_sign = std::strong_ordering::equal},
        ComputeSumSignTestCase{.v = {std::numeric_limits<double>::max(),
                                     std::numeric_limits<double>::denorm_min(),
                                     -std::numeric_limits<double>::max()},
                               .expected_sign = std::strong_ordering::greater},
        ComputeSumSignTestCase{
            .v = {1e100, kInf, -1.0, kInf},
            .expected_sign = std::strong_ordering::greater}));

struct IsDotProductCmpOrEqualTestCase {
  std::vector<double> a;
  std::vector<double> b;
  double bound;
  bool expect_smaller_or_equal;
};

using IsDotProductCmpOrEqualTest =
    testing::TestWithParam<IsDotProductCmpOrEqualTestCase>;

TEST_P(IsDotProductCmpOrEqualTest, PosPos) {
  auto param = GetParam();
  EXPECT_EQ((TightDotProduct<double, double>(param.a, param.b) <= param.bound),
            param.expect_smaller_or_equal);
}

TEST_P(IsDotProductCmpOrEqualTest, PosNeg) {
  auto param = GetParam();
  EXPECT_EQ((TightDotProduct<double, double>(param.a, Negate(param.b)) >=
             -param.bound),
            param.expect_smaller_or_equal);
}

TEST_P(IsDotProductCmpOrEqualTest, NegPos) {
  auto param = GetParam();
  EXPECT_EQ((TightDotProduct<double, double>(Negate(param.a), param.b) >=
             -param.bound),
            param.expect_smaller_or_equal);
}

TEST_P(IsDotProductCmpOrEqualTest, NegNeg) {
  auto param = GetParam();
  EXPECT_EQ((TightDotProduct<double, double>(Negate(param.a),
                                             Negate(param.b)) <= param.bound),
            param.expect_smaller_or_equal);
}

INSTANTIATE_TEST_SUITE_P(
    Values, IsDotProductCmpOrEqualTest,
    testing::Values(
        IsDotProductCmpOrEqualTestCase{
            .a = {}, .b = {}, .bound = 0.0, .expect_smaller_or_equal = true},
        IsDotProductCmpOrEqualTestCase{
            .a = {}, .b = {}, .bound = -1.0, .expect_smaller_or_equal = false},
        IsDotProductCmpOrEqualTestCase{.a = {1.0, 2.0},
                                       .b = {3.0, 4.0},
                                       .bound = 11.0,
                                       .expect_smaller_or_equal = true},
        IsDotProductCmpOrEqualTestCase{.a = {1.0, 2.0},
                                       .b = {3.0, 4.0},
                                       .bound = 10.9,
                                       .expect_smaller_or_equal = false},
        IsDotProductCmpOrEqualTestCase{.a = {1e-308},
                                       .b = {1e-308},
                                       .bound = 0.0,
                                       .expect_smaller_or_equal = false},
        IsDotProductCmpOrEqualTestCase{.a = {1, 1e-308},
                                       .b = {1, 1e-308},
                                       .bound = 1.0,
                                       .expect_smaller_or_equal = false},
        IsDotProductCmpOrEqualTestCase{.a = {1e16, 1.0, -1e16},
                                       .b = {1.0, 1.0, 1.0},
                                       .bound = 1.5,
                                       .expect_smaller_or_equal = true},
        IsDotProductCmpOrEqualTestCase{.a = {1e16, 1.0, -1e16},
                                       .b = {1.0, 1.0, 1.0},
                                       .bound = 0.5,
                                       .expect_smaller_or_equal = false},
        IsDotProductCmpOrEqualTestCase{.a = {1e16, 1e-16, -1e16},
                                       .b = {1.0, 1.0, 1.0},
                                       .bound = 0.0,
                                       .expect_smaller_or_equal = false},
        IsDotProductCmpOrEqualTestCase{.a = {1e16, -1e-16, -1e16},
                                       .b = {1.0, 1.0, 1.0},
                                       .bound = 0.0,
                                       .expect_smaller_or_equal = true},
        IsDotProductCmpOrEqualTestCase{.a = {kInf, -1e-16, 1e16},
                                       .b = {1.0, 1.0, kInf},
                                       .bound = 0.0,
                                       .expect_smaller_or_equal = false},
        IsDotProductCmpOrEqualTestCase{.a = {-kInf, -1e-16, -1e16},
                                       .b = {1.0, 1.0, kInf},
                                       .bound = 0.0,
                                       .expect_smaller_or_equal = true}));

// Test that overflows are handled correctly. This test was failing because of
// overflowing int128.
TEST(IsDotProductCmpOrEqualTest, VeryLongSum) {
  // Compensated sum of (1 << 23) + (1 << 24) = 3 << 23 terms.
  // (1 << 23) * 2 - (1 << 24) * 1
  std::vector<double> v((3 << 23) - 1, 1.0);
  std::vector<double> w(1 << 23, 2.0);
  w.insert(w.end(), (1 << 24) - 1, -1.0);

  EXPECT_EQ((TightDotProduct<double, double>(v, w) <=> 0.0),
            std::strong_ordering::greater);
  v.push_back(1.0);
  w.push_back(-1.0);
  EXPECT_EQ((TightDotProduct<double, double>(v, w) <=> 0.0),
            std::strong_ordering::equal);
  v.push_back(1.0);
  w.push_back(-1.0);
  EXPECT_EQ((TightDotProduct<double, double>(v, w) <=> 0.0),
            std::strong_ordering::less);
}

struct GetTightDotProductBoundsTestCase {
  std::vector<double> a;
  std::vector<double> b;
  std::pair<double, double> expected_bounds;
};

using GetTightDotProductBoundsTest =
    testing::TestWithParam<GetTightDotProductBoundsTestCase>;

TightSum TightDotProductDouble(const std::vector<double>& a,
                               const std::vector<double>& b) {
  return TightDotProduct<double, double>(a, b);
};

TEST_P(GetTightDotProductBoundsTest, PosPos) {
  auto param = GetParam();
  EXPECT_EQ(TightDotProductDouble(param.a, param.b).TightBounds(),
            param.expected_bounds);
}

TEST_P(GetTightDotProductBoundsTest, PosNeg) {
  auto param = GetParam();
  const auto neg_bounds = std::make_pair(-param.expected_bounds.second,
                                         -param.expected_bounds.first);
  EXPECT_EQ(TightDotProductDouble(param.a, Negate(param.b)).TightBounds(),
            neg_bounds);
}

TEST_P(GetTightDotProductBoundsTest, NegPos) {
  auto param = GetParam();
  const auto neg_bounds = std::make_pair(-param.expected_bounds.second,
                                         -param.expected_bounds.first);
  EXPECT_EQ(TightDotProductDouble(Negate(param.a), param.b).TightBounds(),
            neg_bounds);
}

TEST_P(GetTightDotProductBoundsTest, NegNeg) {
  auto param = GetParam();
  EXPECT_EQ(
      TightDotProductDouble(Negate(param.a), Negate(param.b)).TightBounds(),
      param.expected_bounds);
}

INSTANTIATE_TEST_SUITE_P(
    Values, GetTightDotProductBoundsTest,
    testing::Values(
        GetTightDotProductBoundsTestCase{
            .a = {}, .b = {}, .expected_bounds = {0.0, 0.0}},
        GetTightDotProductBoundsTestCase{
            .a = {1.0, 2.0}, .b = {3.0, 4.0}, .expected_bounds = {11.0, 11.0}},
        GetTightDotProductBoundsTestCase{.a = {1e16, 1.0, -1e16},
                                         .b = {1.0, 1.0, 1.0},
                                         .expected_bounds = {1.0, 1.0}},
        GetTightDotProductBoundsTestCase{.a = {1e16, 1e-16, -1e16},
                                         .b = {1.0, 1.0, 1.0},
                                         .expected_bounds = {1e-16, 1e-16}},
        GetTightDotProductBoundsTestCase{.a = {1e16, -1e-16, -1e16},
                                         .b = {1.0, 1.0, 1.0},
                                         .expected_bounds = {-1e-16, -1e-16}},
        GetTightDotProductBoundsTestCase{
            .a = {3.0, std::nextafter(0.0, 1.0)},
            .b = {1.0, std::nextafter(0.0, 1.0)},
            .expected_bounds = {3.0, std::nextafter(3.0, 4.0)}},
        GetTightDotProductBoundsTestCase{
            .a = {3.0, std::nextafter(0.0, 1.0)},
            .b = {1.0, std::nextafter(0.0, -1.0)},
            .expected_bounds = {std::nextafter(3.0, 2.0), 3.0}},
        GetTightDotProductBoundsTestCase{.a = {+kInf, -1.0},
                                         .b = {1.0, -kInf},
                                         .expected_bounds = {+kInf, +kInf}}));

struct ProdBoundsIntIntTestCase {
  int64_t a;
  int64_t b;
  std::pair<double, double> expected_bounds;
};

using ProdBoundsIntIntTest = testing::TestWithParam<ProdBoundsIntIntTestCase>;

TEST_P(ProdBoundsIntIntTest, PosPos) {
  const auto param = GetParam();
  EXPECT_EQ(ProdBounds(param.a, param.b), param.expected_bounds);
  EXPECT_EQ(ProdBounds(param.b, param.a), param.expected_bounds);
}

TEST_P(ProdBoundsIntIntTest, PosNeg) {
  const auto param = GetParam();
  const auto neg_bounds = std::make_pair(-param.expected_bounds.second,
                                         -param.expected_bounds.first);
  EXPECT_EQ(ProdBounds(param.a, -param.b), neg_bounds);
  EXPECT_EQ(ProdBounds(-param.b, param.a), neg_bounds);
}

TEST_P(ProdBoundsIntIntTest, NegPos) {
  const auto param = GetParam();
  const auto neg_bounds = std::make_pair(-param.expected_bounds.second,
                                         -param.expected_bounds.first);
  EXPECT_EQ(ProdBounds(-param.a, param.b), neg_bounds);
  EXPECT_EQ(ProdBounds(param.b, -param.a), neg_bounds);
}

TEST_P(ProdBoundsIntIntTest, NegNeg) {
  const auto param = GetParam();
  EXPECT_EQ(ProdBounds(-param.a, -param.b), param.expected_bounds);
  EXPECT_EQ(ProdBounds(-param.b, -param.a), param.expected_bounds);
}

INSTANTIATE_TEST_SUITE_P(
    Values, ProdBoundsIntIntTest,
    testing::Values(
        ProdBoundsIntIntTestCase{.a = 0, .b = 0, .expected_bounds = {0.0, 0.0}},
        ProdBoundsIntIntTestCase{.a = 0, .b = 7, .expected_bounds = {0.0, 0.0}},
        ProdBoundsIntIntTestCase{.a = 1, .b = 1, .expected_bounds = {1.0, 1.0}},
        ProdBoundsIntIntTestCase{
            .a = 3, .b = 4, .expected_bounds = {12.0, 12.0}},
        ProdBoundsIntIntTestCase{
            .a = (int64_t{1} << 53) - 1,
            .b = 1,
            .expected_bounds = {static_cast<double>((int64_t{1} << 53) - 1),
                                static_cast<double>((int64_t{1} << 53) - 1)}},
        ProdBoundsIntIntTestCase{
            .a = (int64_t{1} << 53) + 1,
            .b = 1,
            .expected_bounds = {std::ldexp(1.0, 53),
                                std::nextafter(std::ldexp(1.0, 53), kInf)}},
        ProdBoundsIntIntTestCase{
            .a = int64_t{1} << 30,
            .b = int64_t{1} << 30,
            .expected_bounds = {std::ldexp(1.0, 60), std::ldexp(1.0, 60)}},
        ProdBoundsIntIntTestCase{
            .a = (int64_t{1} << 30) + 1,
            .b = int64_t{1} << 30,
            .expected_bounds = {std::ldexp(1.0, 60) + std::ldexp(1.0, 30),
                                std::ldexp(1.0, 60) + std::ldexp(1.0, 30)}},
        ProdBoundsIntIntTestCase{
            .a = (int64_t{1} << 53) + 1,
            .b = int64_t{1} << 7,
            .expected_bounds = {std::ldexp(1.0, 60),
                                std::nextafter(std::ldexp(1.0, 60), kInf)}},
        ProdBoundsIntIntTestCase{
            .a = (int64_t{1} << 50) + 1,
            .b = (int64_t{1} << 50) + 1,
            .expected_bounds = {std::ldexp(1.0, 100) + std::ldexp(1.0, 51),
                                std::nextafter(std::ldexp(1.0, 100) +
                                                   std::ldexp(1.0, 51),
                                               kInf)}},
        ProdBoundsIntIntTestCase{
            .a = std::numeric_limits<int64_t>::max(),
            .b = 1,
            .expected_bounds = {std::nextafter(std::ldexp(1.0, 63), 0.0),
                                std::ldexp(1.0, 63)}},
        ProdBoundsIntIntTestCase{
            .a = std::numeric_limits<int64_t>::max(),
            .b = std::numeric_limits<int64_t>::max(),
            .expected_bounds = {std::nextafter(std::ldexp(1.0, 126), 0.0),
                                std::ldexp(1.0, 126)}}));

struct ProdBoundsIntDoubleTestCase {
  int64_t a;
  double b;
  std::pair<double, double> expected_bounds;
};

using ProdBoundsIntDoubleTest =
    testing::TestWithParam<ProdBoundsIntDoubleTestCase>;

TEST_P(ProdBoundsIntDoubleTest, PosPos) {
  const auto param = GetParam();
  EXPECT_EQ(ProdBounds(param.a, param.b), param.expected_bounds);
  EXPECT_EQ(ProdBounds(param.b, param.a), param.expected_bounds);
}

TEST_P(ProdBoundsIntDoubleTest, PosNeg) {
  const auto param = GetParam();
  const auto neg_bounds = std::make_pair(-param.expected_bounds.second,
                                         -param.expected_bounds.first);
  EXPECT_EQ(ProdBounds(param.a, -param.b), neg_bounds);
  EXPECT_EQ(ProdBounds(-param.b, param.a), neg_bounds);
}

TEST_P(ProdBoundsIntDoubleTest, NegPos) {
  const auto param = GetParam();
  const auto neg_bounds = std::make_pair(-param.expected_bounds.second,
                                         -param.expected_bounds.first);
  EXPECT_EQ(ProdBounds(-param.a, param.b), neg_bounds);
  EXPECT_EQ(ProdBounds(param.b, -param.a), neg_bounds);
}

TEST_P(ProdBoundsIntDoubleTest, NegNeg) {
  const auto param = GetParam();
  EXPECT_EQ(ProdBounds(-param.a, -param.b), param.expected_bounds);
  EXPECT_EQ(ProdBounds(-param.b, -param.a), param.expected_bounds);
}

INSTANTIATE_TEST_SUITE_P(
    Values, ProdBoundsIntDoubleTest,
    testing::Values(
        ProdBoundsIntDoubleTestCase{
            .a = 0, .b = 0.0, .expected_bounds = {0.0, 0.0}},
        ProdBoundsIntDoubleTestCase{
            .a = 0, .b = 3.5, .expected_bounds = {0.0, 0.0}},
        ProdBoundsIntDoubleTestCase{
            .a = 5, .b = 0.0, .expected_bounds = {0.0, 0.0}},
        ProdBoundsIntDoubleTestCase{
            .a = 3, .b = 1.5, .expected_bounds = {4.5, 4.5}},
        ProdBoundsIntDoubleTestCase{
            .a = (int64_t{1} << 53) + 1,
            .b = 0.5,
            .expected_bounds = {std::ldexp(1.0, 52),
                                std::nextafter(std::ldexp(1.0, 52), kInf)}},
        ProdBoundsIntDoubleTestCase{
            .a = 3,
            .b = std::nextafter(1.0, 2.0),
            .expected_bounds = {std::nextafter(3.0, 4.0),
                                std::nextafter(std::nextafter(3.0, 4.0),
                                               kInf)}},
        ProdBoundsIntDoubleTestCase{
            .a = (int64_t{1} << 50) + 1,
            .b = 1.5,
            .expected_bounds = {std::ldexp(3.0, 49) + 1.5,
                                std::ldexp(3.0, 49) + 1.5}},
        ProdBoundsIntDoubleTestCase{
            .a = (int64_t{1} << 52) + 1,
            .b = 1.5,
            .expected_bounds = {std::ldexp(3.0, 51) + 1.0,
                                std::ldexp(3.0, 51) + 2.0}}));

struct ProdBoundsDoubleDoubleTestCase {
  double a;
  double b;
  std::pair<double, double> expected_bounds;
};

using ProdBoundsDoubleDoubleTest =
    testing::TestWithParam<ProdBoundsDoubleDoubleTestCase>;

TEST_P(ProdBoundsDoubleDoubleTest, PosPos) {
  const auto param = GetParam();
  EXPECT_EQ(ProdBounds(param.a, param.b), param.expected_bounds);
  EXPECT_EQ(ProdBounds(param.b, param.a), param.expected_bounds);
}

TEST_P(ProdBoundsDoubleDoubleTest, PosNeg) {
  const auto param = GetParam();
  const auto neg_bounds = std::make_pair(-param.expected_bounds.second,
                                         -param.expected_bounds.first);
  EXPECT_EQ(ProdBounds(param.a, -param.b), neg_bounds);
  EXPECT_EQ(ProdBounds(-param.b, param.a), neg_bounds);
}

TEST_P(ProdBoundsDoubleDoubleTest, NegPos) {
  const auto param = GetParam();
  const auto neg_bounds = std::make_pair(-param.expected_bounds.second,
                                         -param.expected_bounds.first);
  EXPECT_EQ(ProdBounds(-param.a, param.b), neg_bounds);
  EXPECT_EQ(ProdBounds(param.b, -param.a), neg_bounds);
}

TEST_P(ProdBoundsDoubleDoubleTest, NegNeg) {
  const auto param = GetParam();
  EXPECT_EQ(ProdBounds(-param.a, -param.b), param.expected_bounds);
  EXPECT_EQ(ProdBounds(-param.b, -param.a), param.expected_bounds);
}

INSTANTIATE_TEST_SUITE_P(
    Values, ProdBoundsDoubleDoubleTest,
    testing::Values(
        ProdBoundsDoubleDoubleTestCase{
            .a = 0.0, .b = 0.0, .expected_bounds = {0.0, 0.0}},
        ProdBoundsDoubleDoubleTestCase{
            .a = 0.0, .b = 3.5, .expected_bounds = {0.0, 0.0}},
        ProdBoundsDoubleDoubleTestCase{
            .a = 1.5, .b = 2.5, .expected_bounds = {3.75, 3.75}},
        ProdBoundsDoubleDoubleTestCase{
            .a = 1.0 + std::ldexp(1.0, -25),
            .b = 1.0 + std::ldexp(1.0, -25),
            .expected_bounds =
                {1.0 + std::ldexp(1.0, -24) + std::ldexp(1.0, -50),
                 1.0 + std::ldexp(1.0, -24) + std::ldexp(1.0, -50)}},
        ProdBoundsDoubleDoubleTestCase{
            .a = 1.0 + std::ldexp(1.0, -30),
            .b = 1.0 + std::ldexp(1.0, -30),
            .expected_bounds = {1.0 + std::ldexp(1.0, -29),
                                std::nextafter(1.0 + std::ldexp(1.0, -29),
                                               kInf)}},
        ProdBoundsDoubleDoubleTestCase{
            .a = std::nextafter(1.0, 2.0),
            .b = std::nextafter(1.0, 2.0),
            .expected_bounds = {1.0 + std::ldexp(1.0, -51),
                                std::nextafter(1.0 + std::ldexp(1.0, -51),
                                               kInf)}},
        ProdBoundsDoubleDoubleTestCase{
            .a = std::nextafter(1.0, 2.0),
            .b = std::nextafter(1.0, 0.0),
            .expected_bounds = {1.0, std::nextafter(1.0, 2.0)}},
        ProdBoundsDoubleDoubleTestCase{
            .a = std::ldexp(1.5, 500),
            .b = std::ldexp(2.5, -400),
            .expected_bounds = {std::ldexp(3.75, 100), std::ldexp(3.75, 100)}},
        ProdBoundsDoubleDoubleTestCase{
            .a = std::numeric_limits<double>::max(),
            .b = 2,
            .expected_bounds =
                {
                    std::numeric_limits<double>::max(),
                    std::numeric_limits<double>::infinity(),
                }},
        ProdBoundsDoubleDoubleTestCase{.a = 0.232366,
                                       .b = 4.94066e-324,
                                       .expected_bounds = {
                                           0.0,
                                           std::nextafter(0.0, 1.0),
                                       }}));

struct ProdFloorCeilIntIntTestCase {
  int64_t a;
  int64_t b;
  int exponent = 0;
  std::pair<std::optional<int64_t>, std::optional<int64_t>> expected_bounds;
};

using ProdFloorCeilIntIntTest =
    testing::TestWithParam<ProdFloorCeilIntIntTestCase>;

TEST_P(ProdFloorCeilIntIntTest, FloorAndCeilMatchExpected) {
  const auto param = GetParam();
  const PowerOfTwo p(param.exponent);
  EXPECT_EQ(ProdFloorCeil(param.a, param.b, p), param.expected_bounds);
  EXPECT_EQ(ProdFloorCeil(param.b, param.a, p), param.expected_bounds);
  if (param.exponent == 0) {
    EXPECT_EQ(ProdFloorCeil(param.a, param.b), param.expected_bounds);
    EXPECT_EQ(ProdFloorCeil(param.b, param.a), param.expected_bounds);
  }
}

INSTANTIATE_TEST_SUITE_P(
    Values, ProdFloorCeilIntIntTest,
    testing::Values(
        ProdFloorCeilIntIntTestCase{.a = 0, .b = 0, .expected_bounds = {0, 0}},
        ProdFloorCeilIntIntTestCase{.a = 0, .b = 7, .expected_bounds = {0, 0}},
        ProdFloorCeilIntIntTestCase{
            .a = 0, .b = -7, .exponent = -10, .expected_bounds = {0, 0}},
        ProdFloorCeilIntIntTestCase{.a = 0,
                                    .b = std::numeric_limits<int64_t>::min(),
                                    .exponent = 10,
                                    .expected_bounds = {0, 0}},
        ProdFloorCeilIntIntTestCase{.a = 1, .b = 1, .expected_bounds = {1, 1}},
        ProdFloorCeilIntIntTestCase{
            .a = 3, .b = 4, .expected_bounds = {12, 12}},
        ProdFloorCeilIntIntTestCase{
            .a = -3, .b = 4, .expected_bounds = {-12, -12}},
        ProdFloorCeilIntIntTestCase{
            .a = -3, .b = -4, .expected_bounds = {12, 12}},
        ProdFloorCeilIntIntTestCase{
            .a = 3, .b = 4, .exponent = 2, .expected_bounds = {48, 48}},
        ProdFloorCeilIntIntTestCase{
            .a = -3, .b = 4, .exponent = 2, .expected_bounds = {-48, -48}},
        ProdFloorCeilIntIntTestCase{
            .a = 3, .b = 4, .exponent = -2, .expected_bounds = {3, 3}},
        ProdFloorCeilIntIntTestCase{
            .a = -3, .b = 4, .exponent = -2, .expected_bounds = {-3, -3}},
        ProdFloorCeilIntIntTestCase{
            .a = 3, .b = 5, .exponent = -2, .expected_bounds = {3, 4}},
        ProdFloorCeilIntIntTestCase{
            .a = -3, .b = 5, .exponent = -2, .expected_bounds = {-4, -3}},
        ProdFloorCeilIntIntTestCase{
            .a = -3, .b = -5, .exponent = -2, .expected_bounds = {3, 4}},
        ProdFloorCeilIntIntTestCase{
            .a = 1, .b = 1, .exponent = -1, .expected_bounds = {0, 1}},
        ProdFloorCeilIntIntTestCase{
            .a = -1, .b = 1, .exponent = -1, .expected_bounds = {-1, 0}},
        ProdFloorCeilIntIntTestCase{
            .a = 1, .b = 1, .exponent = -200, .expected_bounds = {0, 1}},
        ProdFloorCeilIntIntTestCase{
            .a = -1, .b = 1, .exponent = -200, .expected_bounds = {-1, 0}},
        ProdFloorCeilIntIntTestCase{
            .a = (int64_t{1} << 53) + 1,
            .b = 1,
            .expected_bounds = {(int64_t{1} << 53) + 1,
                                (int64_t{1} << 53) + 1}},
        ProdFloorCeilIntIntTestCase{
            .a = -((int64_t{1} << 53) + 1),
            .b = 1,
            .expected_bounds = {-((int64_t{1} << 53) + 1),
                                -((int64_t{1} << 53) + 1)}},
        ProdFloorCeilIntIntTestCase{
            .a = (int64_t{1} << 53) + 1,
            .b = 3,
            .exponent = -1,
            .expected_bounds = {3 * (int64_t{1} << 52) + 1,
                                3 * (int64_t{1} << 52) + 2}},
        ProdFloorCeilIntIntTestCase{
            .a = -((int64_t{1} << 53) + 1),
            .b = 3,
            .exponent = -1,
            .expected_bounds = {-3 * (int64_t{1} << 52) - 2,
                                -3 * (int64_t{1} << 52) - 1}},
        ProdFloorCeilIntIntTestCase{
            .a = (int64_t{1} << 40) + 1,
            .b = (int64_t{1} << 40) + 1,
            .exponent = -20,
            .expected_bounds = {(int64_t{1} << 60) + (int64_t{1} << 21),
                                (int64_t{1} << 60) + (int64_t{1} << 21) + 1}},
        ProdFloorCeilIntIntTestCase{
            .a = (int64_t{1} << 40) + 1,
            .b = -((int64_t{1} << 40) + 1),
            .exponent = -20,
            .expected_bounds = {-(int64_t{1} << 60) - (int64_t{1} << 21) - 1,
                                -(int64_t{1} << 60) - (int64_t{1} << 21)}},
        ProdFloorCeilIntIntTestCase{
            .a = std::numeric_limits<int64_t>::max(),
            .b = 1,
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::numeric_limits<int64_t>::max()}},
        ProdFloorCeilIntIntTestCase{
            .a = -std::numeric_limits<int64_t>::max(),
            .b = 1,
            .expected_bounds = {std::numeric_limits<int64_t>::min() + 1,
                                std::numeric_limits<int64_t>::min() + 1}},
        ProdFloorCeilIntIntTestCase{
            .a = std::numeric_limits<int64_t>::max(),
            .b = 2,
            .exponent = -1,
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::numeric_limits<int64_t>::max()}},
        ProdFloorCeilIntIntTestCase{
            .a = -std::numeric_limits<int64_t>::max(),
            .b = 2,
            .exponent = -1,
            .expected_bounds = {std::numeric_limits<int64_t>::min() + 1,
                                std::numeric_limits<int64_t>::min() + 1}},
        // (2^32 - 1) * (2^32 + 1) * 2^-1 = 2^63 - 0.5 = kMaxInt + 0.5.
        ProdFloorCeilIntIntTestCase{
            .a = (int64_t{1} << 32) - 1,
            .b = (int64_t{1} << 32) + 1,
            .exponent = -1,
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        // -(2^32 - 1) * (2^32 + 1) * 2^-1 = -2^63 + 0.5 = kMinInt + 0.5.
        ProdFloorCeilIntIntTestCase{
            .a = -((int64_t{1} << 32) - 1),
            .b = (int64_t{1} << 32) + 1,
            .exponent = -1,
            .expected_bounds = {std::numeric_limits<int64_t>::min(),
                                std::numeric_limits<int64_t>::min() + 1}},
        // Exact 2^63 and -2^63 (kMinInt).
        ProdFloorCeilIntIntTestCase{
            .a = int64_t{1} << 62,
            .b = 2,
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        ProdFloorCeilIntIntTestCase{
            .a = -(int64_t{1} << 62),
            .b = 2,
            .expected_bounds = {std::numeric_limits<int64_t>::min(),
                                std::numeric_limits<int64_t>::min()}},
        ProdFloorCeilIntIntTestCase{
            .a = std::numeric_limits<int64_t>::min(),
            .b = 1,
            .expected_bounds = {std::numeric_limits<int64_t>::min(),
                                std::numeric_limits<int64_t>::min()}},
        ProdFloorCeilIntIntTestCase{
            .a = std::numeric_limits<int64_t>::min(),
            .b = 2,
            .exponent = -1,
            .expected_bounds = {std::numeric_limits<int64_t>::min(),
                                std::numeric_limits<int64_t>::min()}},
        ProdFloorCeilIntIntTestCase{
            .a = std::numeric_limits<int64_t>::min(),
            .b = -1,
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        // -(2^63 + 0.5): 274177 * 67280421310721 = 2^64 + 1.
        ProdFloorCeilIntIntTestCase{
            .a = -274177,
            .b = 67280421310721,
            .exponent = -1,
            .expected_bounds = {std::nullopt,
                                std::numeric_limits<int64_t>::min()}},
        ProdFloorCeilIntIntTestCase{
            .a = std::numeric_limits<int64_t>::max(),
            .b = 2,
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        ProdFloorCeilIntIntTestCase{
            .a = -std::numeric_limits<int64_t>::max(),
            .b = 2,
            .expected_bounds = {std::nullopt,
                                std::numeric_limits<int64_t>::min()}},
        ProdFloorCeilIntIntTestCase{
            .a = int64_t{1} << 32,
            .b = int64_t{1} << 32,
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        ProdFloorCeilIntIntTestCase{
            .a = std::numeric_limits<int64_t>::max(),
            .b = std::numeric_limits<int64_t>::max(),
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        ProdFloorCeilIntIntTestCase{
            .a = std::numeric_limits<int64_t>::min(),
            .b = std::numeric_limits<int64_t>::max(),
            .expected_bounds = {std::nullopt,
                                std::numeric_limits<int64_t>::min()}},
        ProdFloorCeilIntIntTestCase{
            .a = std::numeric_limits<int64_t>::min(),
            .b = std::numeric_limits<int64_t>::min(),
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}}));

struct ProdFloorCeilIntDoubleTestCase {
  int64_t a;
  double b;
  int exponent = 0;
  std::pair<std::optional<int64_t>, std::optional<int64_t>> expected_bounds;
};

using ProdFloorCeilIntDoubleTest =
    testing::TestWithParam<ProdFloorCeilIntDoubleTestCase>;

TEST_P(ProdFloorCeilIntDoubleTest, FloorAndCeilMatchExpected) {
  const auto param = GetParam();
  const PowerOfTwo p(param.exponent);
  EXPECT_EQ(ProdFloorCeil(param.a, param.b, p), param.expected_bounds);
  EXPECT_EQ(ProdFloorCeil(param.b, param.a, p), param.expected_bounds);
  if (param.exponent == 0) {
    EXPECT_EQ(ProdFloorCeil(param.a, param.b), param.expected_bounds);
    EXPECT_EQ(ProdFloorCeil(param.b, param.a), param.expected_bounds);
  }
}

INSTANTIATE_TEST_SUITE_P(
    Values, ProdFloorCeilIntDoubleTest,
    testing::Values(
        ProdFloorCeilIntDoubleTestCase{
            .a = 0, .b = 0.0, .expected_bounds = {0, 0}},
        ProdFloorCeilIntDoubleTestCase{
            .a = 0, .b = -3.5, .expected_bounds = {0, 0}},
        ProdFloorCeilIntDoubleTestCase{
            .a = -5, .b = 0.0, .expected_bounds = {0, 0}},
        ProdFloorCeilIntDoubleTestCase{
            .a = 5, .b = -0.0, .expected_bounds = {0, 0}},
        ProdFloorCeilIntDoubleTestCase{
            .a = 3, .b = 1.5, .expected_bounds = {4, 5}},
        ProdFloorCeilIntDoubleTestCase{
            .a = -3, .b = 1.5, .expected_bounds = {-5, -4}},
        ProdFloorCeilIntDoubleTestCase{
            .a = 3, .b = -1.5, .expected_bounds = {-5, -4}},
        ProdFloorCeilIntDoubleTestCase{
            .a = -3, .b = -1.5, .expected_bounds = {4, 5}},
        ProdFloorCeilIntDoubleTestCase{
            .a = 4, .b = 1.5, .expected_bounds = {6, 6}},
        ProdFloorCeilIntDoubleTestCase{
            .a = -4, .b = 1.5, .expected_bounds = {-6, -6}},
        ProdFloorCeilIntDoubleTestCase{
            .a = 3, .b = 1.5, .exponent = 1, .expected_bounds = {9, 9}},
        ProdFloorCeilIntDoubleTestCase{
            .a = -3, .b = 1.5, .exponent = 1, .expected_bounds = {-9, -9}},
        ProdFloorCeilIntDoubleTestCase{
            .a = 3, .b = 1.5, .exponent = -1, .expected_bounds = {2, 3}},
        ProdFloorCeilIntDoubleTestCase{
            .a = -3, .b = 1.5, .exponent = -1, .expected_bounds = {-3, -2}},
        ProdFloorCeilIntDoubleTestCase{
            .a = 1,
            .b = std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {0, 1}},
        ProdFloorCeilIntDoubleTestCase{
            .a = -1,
            .b = std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {-1, 0}},
        ProdFloorCeilIntDoubleTestCase{
            .a = 1,
            .b = -std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {-1, 0}},
        ProdFloorCeilIntDoubleTestCase{
            .a = 3, .b = std::nextafter(1.0, 2.0), .expected_bounds = {3, 4}},
        ProdFloorCeilIntDoubleTestCase{.a = -3,
                                       .b = std::nextafter(1.0, 2.0),
                                       .expected_bounds = {-4, -3}},
        ProdFloorCeilIntDoubleTestCase{
            .a = 3, .b = std::nextafter(1.0, 0.0), .expected_bounds = {2, 3}},
        ProdFloorCeilIntDoubleTestCase{.a = -3,
                                       .b = std::nextafter(1.0, 0.0),
                                       .expected_bounds = {-3, -2}},
        ProdFloorCeilIntDoubleTestCase{
            .a = (int64_t{1} << 53) + 1,
            .b = 0.5,
            .expected_bounds = {int64_t{1} << 52, (int64_t{1} << 52) + 1}},
        ProdFloorCeilIntDoubleTestCase{
            .a = -((int64_t{1} << 53) + 1),
            .b = 0.5,
            .expected_bounds = {-(int64_t{1} << 52) - 1, -(int64_t{1} << 52)}},
        ProdFloorCeilIntDoubleTestCase{
            .a = (int64_t{1} << 52) + 1,
            .b = 1.5,
            .expected_bounds = {3 * (int64_t{1} << 51) + 1,
                                3 * (int64_t{1} << 51) + 2}},
        ProdFloorCeilIntDoubleTestCase{
            .a = (int64_t{1} << 50) + 1,
            .b = -1.5,
            .exponent = 2,
            .expected_bounds = {-3 * (int64_t{1} << 51) - 6,
                                -3 * (int64_t{1} << 51) - 6}},
        ProdFloorCeilIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::max(),
            .b = 1.0,
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::numeric_limits<int64_t>::max()}},
        ProdFloorCeilIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::max(),
            .b = -1.0,
            .expected_bounds = {std::numeric_limits<int64_t>::min() + 1,
                                std::numeric_limits<int64_t>::min() + 1}},
        ProdFloorCeilIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::max(),
            .b = 0.5,
            .expected_bounds = {std::numeric_limits<int64_t>::max() / 2,
                                std::numeric_limits<int64_t>::max() / 2 + 1}},
        ProdFloorCeilIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::max(),
            .b = -0.5,
            .expected_bounds = {-std::numeric_limits<int64_t>::max() / 2 - 1,
                                -std::numeric_limits<int64_t>::max() / 2}},
        ProdFloorCeilIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::min(),
            .b = 1.0,
            .expected_bounds = {std::numeric_limits<int64_t>::min(),
                                std::numeric_limits<int64_t>::min()}},
        ProdFloorCeilIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::min(),
            .b = -1.0,
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        ProdFloorCeilIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::min(),
            .b = 0.5,
            .expected_bounds = {std::numeric_limits<int64_t>::min() / 2,
                                std::numeric_limits<int64_t>::min() / 2}},
        ProdFloorCeilIntDoubleTestCase{
            .a = 1,
            .b = std::ldexp(1.0, 63),
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        ProdFloorCeilIntDoubleTestCase{
            .a = -1,
            .b = std::ldexp(1.0, 63),
            .expected_bounds = {std::numeric_limits<int64_t>::min(),
                                std::numeric_limits<int64_t>::min()}},
        ProdFloorCeilIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::max(),
            .b = std::nextafter(1.0, 2.0),
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        ProdFloorCeilIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::min(),
            .b = std::nextafter(1.0, 2.0),
            .expected_bounds = {std::nullopt,
                                std::numeric_limits<int64_t>::min()}},
        ProdFloorCeilIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::min(),
            .b = std::nextafter(1.0, 0.0),
            .expected_bounds = {std::numeric_limits<int64_t>::min() + 1024,
                                std::numeric_limits<int64_t>::min() + 1024}},
        ProdFloorCeilIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::max(),
            .b = 2.0,
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        ProdFloorCeilIntDoubleTestCase{
            .a = 1,
            .b = 1e100,
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        ProdFloorCeilIntDoubleTestCase{
            .a = -1,
            .b = 1e100,
            .expected_bounds = {std::nullopt,
                                std::numeric_limits<int64_t>::min()}}));

struct ProdFloorCeilDoubleDoubleTestCase {
  double a;
  double b;
  int exponent = 0;
  std::pair<std::optional<int64_t>, std::optional<int64_t>> expected_bounds;
};

using ProdFloorCeilDoubleDoubleTest =
    testing::TestWithParam<ProdFloorCeilDoubleDoubleTestCase>;

TEST_P(ProdFloorCeilDoubleDoubleTest, FloorAndCeilMatchExpected) {
  const auto param = GetParam();
  const PowerOfTwo p(param.exponent);
  EXPECT_EQ(ProdFloorCeil(param.a, param.b, p), param.expected_bounds);
  EXPECT_EQ(ProdFloorCeil(param.b, param.a, p), param.expected_bounds);
  if (param.exponent == 0) {
    EXPECT_EQ(ProdFloorCeil(param.a, param.b), param.expected_bounds);
    EXPECT_EQ(ProdFloorCeil(param.b, param.a), param.expected_bounds);
  }
}

INSTANTIATE_TEST_SUITE_P(
    Values, ProdFloorCeilDoubleDoubleTest,
    testing::Values(
        ProdFloorCeilDoubleDoubleTestCase{
            .a = 0.0, .b = 0.0, .expected_bounds = {0, 0}},
        ProdFloorCeilDoubleDoubleTestCase{
            .a = -0.0, .b = 3.5, .expected_bounds = {0, 0}},
        ProdFloorCeilDoubleDoubleTestCase{
            .a = 1.5, .b = 2.0, .expected_bounds = {3, 3}},
        ProdFloorCeilDoubleDoubleTestCase{
            .a = -1.5, .b = 2.0, .expected_bounds = {-3, -3}},
        ProdFloorCeilDoubleDoubleTestCase{
            .a = 1.5, .b = 2.5, .expected_bounds = {3, 4}},
        ProdFloorCeilDoubleDoubleTestCase{
            .a = -1.5, .b = 2.5, .expected_bounds = {-4, -3}},
        ProdFloorCeilDoubleDoubleTestCase{
            .a = -1.5, .b = -2.5, .expected_bounds = {3, 4}},
        ProdFloorCeilDoubleDoubleTestCase{
            .a = 1.5, .b = 2.5, .exponent = 2, .expected_bounds = {15, 15}},
        ProdFloorCeilDoubleDoubleTestCase{
            .a = -1.5, .b = 2.5, .exponent = 2, .expected_bounds = {-15, -15}},
        ProdFloorCeilDoubleDoubleTestCase{
            .a = 1.5, .b = 2.5, .exponent = -2, .expected_bounds = {0, 1}},
        ProdFloorCeilDoubleDoubleTestCase{
            .a = -1.5, .b = 2.5, .exponent = -2, .expected_bounds = {-1, 0}},
        ProdFloorCeilDoubleDoubleTestCase{
            .a = 1.0,
            .b = std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {0, 1}},
        ProdFloorCeilDoubleDoubleTestCase{
            .a = -1.0,
            .b = std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {-1, 0}},
        ProdFloorCeilDoubleDoubleTestCase{
            .a = std::numeric_limits<double>::denorm_min(),
            .b = std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {0, 1}},
        ProdFloorCeilDoubleDoubleTestCase{
            .a = -std::numeric_limits<double>::denorm_min(),
            .b = std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {-1, 0}},
        ProdFloorCeilDoubleDoubleTestCase{.a = std::nextafter(1.0, 2.0),
                                          .b = std::nextafter(1.0, 2.0),
                                          .expected_bounds = {1, 2}},
        ProdFloorCeilDoubleDoubleTestCase{.a = -std::nextafter(1.0, 2.0),
                                          .b = std::nextafter(1.0, 2.0),
                                          .expected_bounds = {-2, -1}},
        ProdFloorCeilDoubleDoubleTestCase{.a = std::nextafter(1.0, 2.0),
                                          .b = std::nextafter(1.0, 0.0),
                                          .expected_bounds = {1, 2}},
        ProdFloorCeilDoubleDoubleTestCase{.a = -std::nextafter(1.0, 2.0),
                                          .b = std::nextafter(1.0, 0.0),
                                          .expected_bounds = {-2, -1}},
        ProdFloorCeilDoubleDoubleTestCase{.a = std::nextafter(1.0, 0.0),
                                          .b = std::nextafter(1.0, 0.0),
                                          .expected_bounds = {0, 1}},
        ProdFloorCeilDoubleDoubleTestCase{.a = -std::nextafter(1.0, 0.0),
                                          .b = std::nextafter(1.0, 0.0),
                                          .expected_bounds = {-1, 0}},
        ProdFloorCeilDoubleDoubleTestCase{
            .a = std::ldexp(1.0, 30) + 1.0,
            .b = std::ldexp(1.0, 30) + 1.0,
            .expected_bounds = {(int64_t{1} << 60) + (int64_t{1} << 31) + 1,
                                (int64_t{1} << 60) + (int64_t{1} << 31) + 1}},
        ProdFloorCeilDoubleDoubleTestCase{
            .a = std::ldexp(1.0, 30) + 1.0,
            .b = std::ldexp(1.0, 30) + 0.5,
            .expected_bounds = {(int64_t{1} << 60) + (int64_t{3} << 29),
                                (int64_t{1} << 60) + (int64_t{3} << 29) + 1}},
        ProdFloorCeilDoubleDoubleTestCase{
            .a = std::ldexp(1.0, 30) + 1.0,
            .b = -(std::ldexp(1.0, 30) + 0.5),
            .expected_bounds = {-(int64_t{1} << 60) - (int64_t{3} << 29) - 1,
                                -(int64_t{1} << 60) - (int64_t{3} << 29)}},
        ProdFloorCeilDoubleDoubleTestCase{.a = std::ldexp(1.5, 500),
                                          .b = std::ldexp(2.5, -500),
                                          .expected_bounds = {3, 4}},
        ProdFloorCeilDoubleDoubleTestCase{.a = -std::ldexp(1.5, 500),
                                          .b = std::ldexp(2.5, -500),
                                          .expected_bounds = {-4, -3}},
        ProdFloorCeilDoubleDoubleTestCase{
            .a = 1.0,
            .b = std::ldexp(1.0, 63),
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        ProdFloorCeilDoubleDoubleTestCase{
            .a = 1.0,
            .b = -std::ldexp(1.0, 63),
            .expected_bounds = {std::numeric_limits<int64_t>::min(),
                                std::numeric_limits<int64_t>::min()}},
        ProdFloorCeilDoubleDoubleTestCase{
            .a = std::nextafter(1.0, 0.0),
            .b = std::ldexp(1.0, 63),
            .expected_bounds = {std::numeric_limits<int64_t>::max() - 1023,
                                std::numeric_limits<int64_t>::max() - 1023}},
        ProdFloorCeilDoubleDoubleTestCase{
            .a = std::nextafter(1.0, 2.0),
            .b = -std::ldexp(1.0, 63),
            .expected_bounds = {std::nullopt,
                                std::numeric_limits<int64_t>::min()}},
        ProdFloorCeilDoubleDoubleTestCase{
            .a = std::ldexp(1.0, 32),
            .b = std::ldexp(1.0, 32),
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        ProdFloorCeilDoubleDoubleTestCase{
            .a = -std::ldexp(1.0, 32),
            .b = std::ldexp(1.0, 32),
            .expected_bounds = {std::nullopt,
                                std::numeric_limits<int64_t>::min()}},
        ProdFloorCeilDoubleDoubleTestCase{
            .a = std::numeric_limits<double>::max(),
            .b = 2.0,
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        ProdFloorCeilDoubleDoubleTestCase{
            .a = -std::numeric_limits<double>::max(),
            .b = 2.0,
            .expected_bounds = {std::nullopt,
                                std::numeric_limits<int64_t>::min()}}));

struct SumBoundsIntIntTestCase {
  int64_t a;
  int64_t b;
  std::pair<double, double> expected_bounds;
};

using SumBoundsIntIntTest = testing::TestWithParam<SumBoundsIntIntTestCase>;

TEST_P(SumBoundsIntIntTest, BoundsMatchExpectedAndTightSum) {
  const auto param = GetParam();
  EXPECT_EQ(SumBounds(param.a, param.b), param.expected_bounds);
  EXPECT_EQ(SumBounds(param.b, param.a), param.expected_bounds);
  EXPECT_EQ(SumBounds(param.a, param.b),
            TightSum().Add(param.a).Add(param.b).TightBounds());
}

INSTANTIATE_TEST_SUITE_P(
    Values, SumBoundsIntIntTest,
    testing::Values(
        SumBoundsIntIntTestCase{.a = 0, .b = 0, .expected_bounds = {0.0, 0.0}},
        SumBoundsIntIntTestCase{.a = 0, .b = 7, .expected_bounds = {7.0, 7.0}},
        SumBoundsIntIntTestCase{
            .a = 0, .b = -7, .expected_bounds = {-7.0, -7.0}},
        SumBoundsIntIntTestCase{.a = 3, .b = 4, .expected_bounds = {7.0, 7.0}},
        SumBoundsIntIntTestCase{.a = -3, .b = 4, .expected_bounds = {1.0, 1.0}},
        SumBoundsIntIntTestCase{
            .a = 3, .b = -4, .expected_bounds = {-1.0, -1.0}},
        SumBoundsIntIntTestCase{
            .a = -3, .b = -4, .expected_bounds = {-7.0, -7.0}},
        SumBoundsIntIntTestCase{
            .a = 42, .b = -42, .expected_bounds = {0.0, 0.0}},
        // Precision boundary around 2^53.
        SumBoundsIntIntTestCase{
            .a = (int64_t{1} << 53) - 1,
            .b = 0,
            .expected_bounds = {std::nextafter(std::ldexp(1.0, 53), 0.0),
                                std::nextafter(std::ldexp(1.0, 53), 0.0)}},
        SumBoundsIntIntTestCase{
            .a = int64_t{1} << 53,
            .b = 1,
            .expected_bounds = {std::ldexp(1.0, 53),
                                std::nextafter(std::ldexp(1.0, 53), kInf)}},
        SumBoundsIntIntTestCase{
            .a = -(int64_t{1} << 53),
            .b = -1,
            .expected_bounds = {std::nextafter(-std::ldexp(1.0, 53), -kInf),
                                -std::ldexp(1.0, 53)}},
        SumBoundsIntIntTestCase{
            .a = (int64_t{1} << 53) + 1,
            .b = 1,
            .expected_bounds = {std::nextafter(std::ldexp(1.0, 53), kInf),
                                std::nextafter(std::ldexp(1.0, 53), kInf)}},
        SumBoundsIntIntTestCase{
            .a = (int64_t{1} << 53) + 1,
            .b = -1,
            .expected_bounds = {std::ldexp(1.0, 53), std::ldexp(1.0, 53)}},
        // Near and past int64_t overflow (exact 65-bit sums in int128).
        SumBoundsIntIntTestCase{
            .a = std::numeric_limits<int64_t>::max(),
            .b = 0,
            .expected_bounds = {std::nextafter(std::ldexp(1.0, 63), 0.0),
                                std::ldexp(1.0, 63)}},
        SumBoundsIntIntTestCase{
            .a = std::numeric_limits<int64_t>::min(),
            .b = 0,
            .expected_bounds = {-std::ldexp(1.0, 63), -std::ldexp(1.0, 63)}},
        SumBoundsIntIntTestCase{
            .a = std::numeric_limits<int64_t>::max(),
            .b = 1,
            .expected_bounds = {std::ldexp(1.0, 63), std::ldexp(1.0, 63)}},
        SumBoundsIntIntTestCase{
            .a = std::numeric_limits<int64_t>::min(),
            .b = -1,
            .expected_bounds = {std::nextafter(-std::ldexp(1.0, 63), -kInf),
                                -std::ldexp(1.0, 63)}},
        SumBoundsIntIntTestCase{.a = std::numeric_limits<int64_t>::max(),
                                .b = -std::numeric_limits<int64_t>::max(),
                                .expected_bounds = {0.0, 0.0}},
        SumBoundsIntIntTestCase{.a = std::numeric_limits<int64_t>::min(),
                                .b = std::numeric_limits<int64_t>::max(),
                                .expected_bounds = {-1.0, -1.0}},
        SumBoundsIntIntTestCase{
            .a = std::numeric_limits<int64_t>::max(),
            .b = std::numeric_limits<int64_t>::max(),
            .expected_bounds = {std::nextafter(std::ldexp(1.0, 64), 0.0),
                                std::ldexp(1.0, 64)}},
        SumBoundsIntIntTestCase{
            .a = std::numeric_limits<int64_t>::min(),
            .b = std::numeric_limits<int64_t>::min(),
            .expected_bounds = {-std::ldexp(1.0, 64), -std::ldexp(1.0, 64)}},
        SumBoundsIntIntTestCase{
            .a = std::numeric_limits<int64_t>::min(),
            .b = std::numeric_limits<int64_t>::min() + 1,
            .expected_bounds = {-std::ldexp(1.0, 64),
                                std::nextafter(-std::ldexp(1.0, 64), 0.0)}},
        SumBoundsIntIntTestCase{
            .a = int64_t{1} << 62,
            .b = (int64_t{1} << 62) + 1,
            .expected_bounds = {std::ldexp(1.0, 63),
                                std::nextafter(std::ldexp(1.0, 63), kInf)}}));

struct SumBoundsIntDoubleTestCase {
  int64_t a;
  double b;
  std::pair<double, double> expected_bounds;
};

using SumBoundsIntDoubleTest =
    testing::TestWithParam<SumBoundsIntDoubleTestCase>;

TEST_P(SumBoundsIntDoubleTest, BoundsMatchExpectedAndTightSum) {
  const auto param = GetParam();
  EXPECT_EQ(SumBounds(param.a, param.b), param.expected_bounds);
  EXPECT_EQ(SumBounds(param.b, param.a), param.expected_bounds);
  EXPECT_EQ(SumBounds(param.a, param.b),
            TightSum().Add(param.a).Add(param.b).TightBounds());
}

INSTANTIATE_TEST_SUITE_P(
    Values, SumBoundsIntDoubleTest,
    testing::Values(
        // Zeros (+0.0 and -0.0).
        SumBoundsIntDoubleTestCase{
            .a = 0, .b = 0.0, .expected_bounds = {0.0, 0.0}},
        SumBoundsIntDoubleTestCase{
            .a = 0, .b = -0.0, .expected_bounds = {0.0, 0.0}},
        SumBoundsIntDoubleTestCase{
            .a = 7, .b = -0.0, .expected_bounds = {7.0, 7.0}},
        SumBoundsIntDoubleTestCase{
            .a = 0, .b = 1.5, .expected_bounds = {1.5, 1.5}},
        SumBoundsIntDoubleTestCase{
            .a = 0,
            .b = std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {std::numeric_limits<double>::denorm_min(),
                                std::numeric_limits<double>::denorm_min()}},
        SumBoundsIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::max(),
            .b = 0.0,
            .expected_bounds = {std::nextafter(std::ldexp(1.0, 63), 0.0),
                                std::ldexp(1.0, 63)}},
        SumBoundsIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::min(),
            .b = -0.0,
            .expected_bounds = {-std::ldexp(1.0, 63), -std::ldexp(1.0, 63)}},
        // Small exact, fractional, and canceling values.
        SumBoundsIntDoubleTestCase{
            .a = 3, .b = 1.5, .expected_bounds = {4.5, 4.5}},
        SumBoundsIntDoubleTestCase{
            .a = 5, .b = -5.0, .expected_bounds = {0.0, 0.0}},
        SumBoundsIntDoubleTestCase{
            .a = 1,
            .b = std::ldexp(1.0, -52),
            .expected_bounds = {std::nextafter(1.0, kInf),
                                std::nextafter(1.0, kInf)}},
        SumBoundsIntDoubleTestCase{
            .a = 1,
            .b = std::ldexp(1.0, -53),
            .expected_bounds = {1.0, std::nextafter(1.0, kInf)}},
        SumBoundsIntDoubleTestCase{
            .a = 1,
            .b = -std::ldexp(1.0, -53),
            .expected_bounds = {std::nextafter(1.0, 0.0),
                                std::nextafter(1.0, 0.0)}},
        SumBoundsIntDoubleTestCase{
            .a = 1,
            .b = -std::ldexp(1.0, -54),
            .expected_bounds = {std::nextafter(1.0, 0.0), 1.0}},
        SumBoundsIntDoubleTestCase{
            .a = 1,
            .b = std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {1.0, std::nextafter(1.0, kInf)}},
        SumBoundsIntDoubleTestCase{
            .a = 1,
            .b = -std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {std::nextafter(1.0, 0.0), 1.0}},
        // Boundary between b_term.exponent == -52 (|b| == 1.0) and -53
        // (|b| < 1.0).
        SumBoundsIntDoubleTestCase{
            .a = (int64_t{1} << 53) + 1,
            .b = -1.0,
            .expected_bounds = {std::ldexp(1.0, 53), std::ldexp(1.0, 53)}},
        SumBoundsIntDoubleTestCase{
            .a = (int64_t{1} << 53) + 1,
            .b = 1.0,
            .expected_bounds = {std::nextafter(std::ldexp(1.0, 53), kInf),
                                std::nextafter(std::ldexp(1.0, 53), kInf)}},
        SumBoundsIntDoubleTestCase{
            .a = (int64_t{1} << 53) + 1,
            .b = -std::nextafter(1.0, 0.0),
            .expected_bounds = {std::ldexp(1.0, 53),
                                std::nextafter(std::ldexp(1.0, 53), kInf)}},
        SumBoundsIntDoubleTestCase{
            .a = (int64_t{1} << 53) + 1,
            .b = std::nextafter(1.0, 0.0),
            .expected_bounds = {std::ldexp(1.0, 53),
                                std::nextafter(std::ldexp(1.0, 53), kInf)}},
        SumBoundsIntDoubleTestCase{
            .a = -(int64_t{1} << 53) - 1,
            .b = 1.0,
            .expected_bounds = {-std::ldexp(1.0, 53), -std::ldexp(1.0, 53)}},
        SumBoundsIntDoubleTestCase{
            .a = -(int64_t{1} << 53) - 1,
            .b = std::nextafter(1.0, 0.0),
            .expected_bounds = {std::nextafter(-std::ldexp(1.0, 53), -kInf),
                                -std::ldexp(1.0, 53)}},
        SumBoundsIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::max(),
            .b = 1.0,
            .expected_bounds = {std::ldexp(1.0, 63), std::ldexp(1.0, 63)}},
        SumBoundsIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::max(),
            .b = std::nextafter(1.0, 0.0),
            .expected_bounds = {std::nextafter(std::ldexp(1.0, 63), 0.0),
                                std::ldexp(1.0, 63)}},
        SumBoundsIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::max(),
            .b = -std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {std::nextafter(std::ldexp(1.0, 63), 0.0),
                                std::ldexp(1.0, 63)}},
        SumBoundsIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::min(),
            .b = -1.0,
            .expected_bounds = {std::nextafter(-std::ldexp(1.0, 63), -kInf),
                                -std::ldexp(1.0, 63)}},
        SumBoundsIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::min(),
            .b = 1.0,
            .expected_bounds = {-std::ldexp(1.0, 63),
                                std::nextafter(-std::ldexp(1.0, 63), 0.0)}},
        SumBoundsIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::min(),
            .b = -std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {std::nextafter(-std::ldexp(1.0, 63), -kInf),
                                -std::ldexp(1.0, 63)}},
        SumBoundsIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::min(),
            .b = std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {-std::ldexp(1.0, 63),
                                std::nextafter(-std::ldexp(1.0, 63), 0.0)}},
        // Cancellation at exponent in [0, 64].
        SumBoundsIntDoubleTestCase{.a = std::numeric_limits<int64_t>::min(),
                                   .b = std::ldexp(1.0, 63),
                                   .expected_bounds = {0.0, 0.0}},
        SumBoundsIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::min(),
            .b = -std::ldexp(1.0, 63),
            .expected_bounds = {-std::ldexp(1.0, 64), -std::ldexp(1.0, 64)}},
        SumBoundsIntDoubleTestCase{.a = std::numeric_limits<int64_t>::max(),
                                   .b = -std::ldexp(1.0, 63),
                                   .expected_bounds = {-1.0, -1.0}},
        // Boundary between b_term.exponent == 64 (2^116) and 65 (2^117).
        SumBoundsIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::min(),
            .b = std::ldexp(1.0, 116),
            .expected_bounds = {std::nextafter(std::ldexp(1.0, 116), 0.0),
                                std::nextafter(std::ldexp(1.0, 116), 0.0)}},
        SumBoundsIntDoubleTestCase{
            .a = -std::numeric_limits<int64_t>::max(),
            .b = std::ldexp(1.0, 116),
            .expected_bounds = {std::nextafter(std::ldexp(1.0, 116), 0.0),
                                std::ldexp(1.0, 116)}},
        SumBoundsIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::min(),
            .b = std::ldexp(1.0, 117),
            .expected_bounds = {std::nextafter(std::ldexp(1.0, 117), 0.0),
                                std::ldexp(1.0, 117)}},
        SumBoundsIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::max(),
            .b = -std::ldexp(1.0, 117),
            .expected_bounds = {-std::ldexp(1.0, 117),
                                std::nextafter(-std::ldexp(1.0, 117), 0.0)}},
        SumBoundsIntDoubleTestCase{
            .a = 1,
            .b = std::ldexp(1.0, 117),
            .expected_bounds = {std::ldexp(1.0, 117),
                                std::nextafter(std::ldexp(1.0, 117), kInf)}},
        // Overflow boundaries at +/-DBL_MAX.
        SumBoundsIntDoubleTestCase{
            .a = 1,
            .b = std::numeric_limits<double>::max(),
            .expected_bounds = {std::numeric_limits<double>::max(), kInf}},
        SumBoundsIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::max(),
            .b = std::numeric_limits<double>::max(),
            .expected_bounds = {std::numeric_limits<double>::max(), kInf}},
        SumBoundsIntDoubleTestCase{
            .a = -1,
            .b = std::numeric_limits<double>::max(),
            .expected_bounds = {std::nextafter(
                                    std::numeric_limits<double>::max(), 0.0),
                                std::numeric_limits<double>::max()}},
        SumBoundsIntDoubleTestCase{
            .a = -1,
            .b = -std::numeric_limits<double>::max(),
            .expected_bounds = {-kInf, -std::numeric_limits<double>::max()}},
        SumBoundsIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::min(),
            .b = -std::numeric_limits<double>::max(),
            .expected_bounds = {-kInf, -std::numeric_limits<double>::max()}},
        SumBoundsIntDoubleTestCase{
            .a = 1,
            .b = -std::numeric_limits<double>::max(),
            .expected_bounds = {
                -std::numeric_limits<double>::max(),
                std::nextafter(-std::numeric_limits<double>::max(), 0.0)}}));

struct SumBoundsDoubleDoubleTestCase {
  double a;
  double b;
  std::pair<double, double> expected_bounds;
};

using SumBoundsDoubleDoubleTest =
    testing::TestWithParam<SumBoundsDoubleDoubleTestCase>;

TEST_P(SumBoundsDoubleDoubleTest, BoundsMatchExpectedAndTightSum) {
  const auto param = GetParam();
  EXPECT_EQ(SumBounds(param.a, param.b), param.expected_bounds);
  EXPECT_EQ(SumBounds(param.b, param.a), param.expected_bounds);
  EXPECT_EQ(SumBounds(param.a, param.b),
            TightSum().Add(param.a).Add(param.b).TightBounds());
}

INSTANTIATE_TEST_SUITE_P(
    Values, SumBoundsDoubleDoubleTest,
    testing::Values(
        // Zeros (+0.0 and -0.0) and exact cancellation.
        SumBoundsDoubleDoubleTestCase{
            .a = 0.0, .b = 0.0, .expected_bounds = {0.0, 0.0}},
        SumBoundsDoubleDoubleTestCase{
            .a = -0.0, .b = -0.0, .expected_bounds = {0.0, 0.0}},
        SumBoundsDoubleDoubleTestCase{
            .a = -0.0, .b = 3.5, .expected_bounds = {3.5, 3.5}},
        SumBoundsDoubleDoubleTestCase{
            .a = 1.0, .b = -1.0, .expected_bounds = {0.0, 0.0}},
        SumBoundsDoubleDoubleTestCase{.a = std::numeric_limits<double>::max(),
                                      .b = -std::numeric_limits<double>::max(),
                                      .expected_bounds = {0.0, 0.0}},
        // Subnormals and normal transition.
        SumBoundsDoubleDoubleTestCase{
            .a = std::numeric_limits<double>::denorm_min(),
            .b = std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {2.0 * std::numeric_limits<double>::denorm_min(),
                                2.0 *
                                    std::numeric_limits<double>::denorm_min()}},
        SumBoundsDoubleDoubleTestCase{
            .a = std::numeric_limits<double>::denorm_min(),
            .b = -std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {0.0, 0.0}},
        SumBoundsDoubleDoubleTestCase{
            .a = std::nextafter(std::numeric_limits<double>::min(), 0.0),
            .b = std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {std::numeric_limits<double>::min(),
                                std::numeric_limits<double>::min()}},
        // Exact vs rounded up vs rounded down around binade edges.
        SumBoundsDoubleDoubleTestCase{
            .a = 1.0,
            .b = std::ldexp(1.0, -52),
            .expected_bounds = {std::nextafter(1.0, kInf),
                                std::nextafter(1.0, kInf)}},
        SumBoundsDoubleDoubleTestCase{
            .a = 1.0,
            .b = std::ldexp(1.0, -53),
            .expected_bounds = {1.0, std::nextafter(1.0, kInf)}},
        SumBoundsDoubleDoubleTestCase{
            .a = 1.0,
            .b = std::ldexp(1.0, -53) + std::ldexp(1.0, -54),
            .expected_bounds = {1.0, std::nextafter(1.0, kInf)}},
        SumBoundsDoubleDoubleTestCase{
            .a = 1.0,
            .b = -std::ldexp(1.0, -53),
            .expected_bounds = {std::nextafter(1.0, 0.0),
                                std::nextafter(1.0, 0.0)}},
        SumBoundsDoubleDoubleTestCase{
            .a = 1.0,
            .b = -std::ldexp(1.0, -54),
            .expected_bounds = {std::nextafter(1.0, 0.0), 1.0}},
        SumBoundsDoubleDoubleTestCase{
            .a = 1.0,
            .b = std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {1.0, std::nextafter(1.0, kInf)}},
        SumBoundsDoubleDoubleTestCase{
            .a = 1.0,
            .b = -std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {std::nextafter(1.0, 0.0), 1.0}},
        SumBoundsDoubleDoubleTestCase{
            .a = 1.0 + std::ldexp(1.0, -52),
            .b = 1.0 - std::ldexp(1.0, -53),
            .expected_bounds = {2.0, std::nextafter(2.0, kInf)}},
        SumBoundsDoubleDoubleTestCase{
            .a = 1.0 + std::ldexp(1.0, -52),
            .b = 1.0 - 3.0 * std::ldexp(1.0, -53),
            .expected_bounds = {std::nextafter(2.0, 0.0), 2.0}},
        SumBoundsDoubleDoubleTestCase{
            .a = -std::ldexp(1.0, 53),
            .b = 0.5,
            .expected_bounds = {-std::ldexp(1.0, 53),
                                std::nextafter(-std::ldexp(1.0, 53), 0.0)}},
        SumBoundsDoubleDoubleTestCase{
            .a = 0.1,
            .b = 0.2,
            .expected_bounds = {std::nextafter(0.1 + 0.2, 0.0), 0.1 + 0.2}},
        // Overflow and near-overflow around +/-DBL_MAX.
        SumBoundsDoubleDoubleTestCase{
            .a = std::numeric_limits<double>::max(),
            .b = std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {std::numeric_limits<double>::max(), kInf}},
        SumBoundsDoubleDoubleTestCase{
            .a = std::numeric_limits<double>::max(),
            .b = std::ldexp(1.0, 970),
            .expected_bounds = {std::numeric_limits<double>::max(), kInf}},
        SumBoundsDoubleDoubleTestCase{
            .a = std::numeric_limits<double>::max(),
            .b = std::numeric_limits<double>::max(),
            .expected_bounds = {std::numeric_limits<double>::max(), kInf}},
        SumBoundsDoubleDoubleTestCase{
            .a = std::numeric_limits<double>::max(),
            .b = -std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {std::nextafter(
                                    std::numeric_limits<double>::max(), 0.0),
                                std::numeric_limits<double>::max()}},
        SumBoundsDoubleDoubleTestCase{
            .a = std::numeric_limits<double>::max(),
            .b = -std::ldexp(1.0, 971),
            .expected_bounds =
                {std::nextafter(std::numeric_limits<double>::max(), 0.0),
                 std::nextafter(std::numeric_limits<double>::max(), 0.0)}},
        SumBoundsDoubleDoubleTestCase{
            .a = -std::numeric_limits<double>::max(),
            .b = -std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {-kInf, -std::numeric_limits<double>::max()}},
        SumBoundsDoubleDoubleTestCase{
            .a = -std::numeric_limits<double>::max(),
            .b = -std::numeric_limits<double>::max(),
            .expected_bounds = {-kInf, -std::numeric_limits<double>::max()}},
        SumBoundsDoubleDoubleTestCase{
            .a = -std::numeric_limits<double>::max(),
            .b = std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {
                -std::numeric_limits<double>::max(),
                std::nextafter(-std::numeric_limits<double>::max(), 0.0)}}));

TEST(SumBoundsTest, NormalizesNegativeZeroToPositiveZero) {
  for (const auto [lb, ub] :
       {SumBounds(-0.0, -0.0), SumBounds(-0.0, 0.0), SumBounds(0.0, -0.0),
        SumBounds(int64_t{0}, -0.0), SumBounds(-0.0, int64_t{0}),
        SumBounds(1.0, -1.0), SumBounds(int64_t{5}, -5.0)}) {
    EXPECT_EQ(lb, 0.0);
    EXPECT_EQ(ub, 0.0);
    EXPECT_FALSE(std::signbit(lb));
    EXPECT_FALSE(std::signbit(ub));
  }
}

struct SumFloorCeilIntIntTestCase {
  int64_t a;
  int64_t b;
  std::pair<std::optional<int64_t>, std::optional<int64_t>> expected_bounds;
};

using SumFloorCeilIntIntTest =
    testing::TestWithParam<SumFloorCeilIntIntTestCase>;

TEST_P(SumFloorCeilIntIntTest, FloorAndCeilMatchExpected) {
  const auto param = GetParam();
  EXPECT_EQ(SumFloorCeil(param.a, param.b), param.expected_bounds);
  EXPECT_EQ(SumFloorCeil(param.b, param.a), param.expected_bounds);
}

INSTANTIATE_TEST_SUITE_P(
    Values, SumFloorCeilIntIntTest,
    testing::Values(
        SumFloorCeilIntIntTestCase{.a = 0, .b = 0, .expected_bounds = {0, 0}},
        SumFloorCeilIntIntTestCase{.a = 0, .b = 7, .expected_bounds = {7, 7}},
        SumFloorCeilIntIntTestCase{
            .a = 0, .b = -7, .expected_bounds = {-7, -7}},
        SumFloorCeilIntIntTestCase{.a = 3, .b = 4, .expected_bounds = {7, 7}},
        SumFloorCeilIntIntTestCase{.a = -3, .b = 4, .expected_bounds = {1, 1}},
        SumFloorCeilIntIntTestCase{
            .a = 3, .b = -4, .expected_bounds = {-1, -1}},
        SumFloorCeilIntIntTestCase{
            .a = -3, .b = -4, .expected_bounds = {-7, -7}},
        SumFloorCeilIntIntTestCase{
            .a = 42, .b = -42, .expected_bounds = {0, 0}},
        SumFloorCeilIntIntTestCase{
            .a = std::numeric_limits<int64_t>::max(),
            .b = 0,
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::numeric_limits<int64_t>::max()}},
        SumFloorCeilIntIntTestCase{
            .a = std::numeric_limits<int64_t>::min(),
            .b = 0,
            .expected_bounds = {std::numeric_limits<int64_t>::min(),
                                std::numeric_limits<int64_t>::min()}},
        SumFloorCeilIntIntTestCase{.a = std::numeric_limits<int64_t>::max(),
                                   .b = -std::numeric_limits<int64_t>::max(),
                                   .expected_bounds = {0, 0}},
        SumFloorCeilIntIntTestCase{.a = std::numeric_limits<int64_t>::min(),
                                   .b = std::numeric_limits<int64_t>::max(),
                                   .expected_bounds = {-1, -1}},
        SumFloorCeilIntIntTestCase{.a = std::numeric_limits<int64_t>::min() + 1,
                                   .b = std::numeric_limits<int64_t>::max(),
                                   .expected_bounds = {0, 0}},
        SumFloorCeilIntIntTestCase{
            .a = std::numeric_limits<int64_t>::max() - 1,
            .b = 1,
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::numeric_limits<int64_t>::max()}},
        SumFloorCeilIntIntTestCase{
            .a = std::numeric_limits<int64_t>::min() + 1,
            .b = -1,
            .expected_bounds = {std::numeric_limits<int64_t>::min(),
                                std::numeric_limits<int64_t>::min()}},
        SumFloorCeilIntIntTestCase{
            .a = -(int64_t{1} << 62),
            .b = -(int64_t{1} << 62),
            .expected_bounds = {std::numeric_limits<int64_t>::min(),
                                std::numeric_limits<int64_t>::min()}},
        // Overflows above kMaxInt.
        SumFloorCeilIntIntTestCase{
            .a = std::numeric_limits<int64_t>::max(),
            .b = 1,
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        SumFloorCeilIntIntTestCase{
            .a = int64_t{1} << 62,
            .b = int64_t{1} << 62,
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        SumFloorCeilIntIntTestCase{
            .a = std::numeric_limits<int64_t>::max(),
            .b = std::numeric_limits<int64_t>::max(),
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        // Underflows below kMinInt.
        SumFloorCeilIntIntTestCase{
            .a = std::numeric_limits<int64_t>::min(),
            .b = -1,
            .expected_bounds = {std::nullopt,
                                std::numeric_limits<int64_t>::min()}},
        SumFloorCeilIntIntTestCase{
            .a = std::numeric_limits<int64_t>::min() + 1,
            .b = -2,
            .expected_bounds = {std::nullopt,
                                std::numeric_limits<int64_t>::min()}},
        SumFloorCeilIntIntTestCase{
            .a = std::numeric_limits<int64_t>::min(),
            .b = std::numeric_limits<int64_t>::min(),
            .expected_bounds = {std::nullopt,
                                std::numeric_limits<int64_t>::min()}}));

struct SumFloorCeilIntDoubleTestCase {
  int64_t a;
  double b;
  std::pair<std::optional<int64_t>, std::optional<int64_t>> expected_bounds;
};

using SumFloorCeilIntDoubleTest =
    testing::TestWithParam<SumFloorCeilIntDoubleTestCase>;

TEST_P(SumFloorCeilIntDoubleTest, FloorAndCeilMatchExpected) {
  const auto param = GetParam();
  EXPECT_EQ(SumFloorCeil(param.a, param.b), param.expected_bounds);
  EXPECT_EQ(SumFloorCeil(param.b, param.a), param.expected_bounds);
}

INSTANTIATE_TEST_SUITE_P(
    Values, SumFloorCeilIntDoubleTest,
    testing::Values(
        // Zeros (+0.0 and -0.0).
        SumFloorCeilIntDoubleTestCase{
            .a = 0, .b = 0.0, .expected_bounds = {0, 0}},
        SumFloorCeilIntDoubleTestCase{
            .a = 0, .b = -0.0, .expected_bounds = {0, 0}},
        SumFloorCeilIntDoubleTestCase{
            .a = 5, .b = 0.0, .expected_bounds = {5, 5}},
        SumFloorCeilIntDoubleTestCase{
            .a = -5, .b = -0.0, .expected_bounds = {-5, -5}},
        SumFloorCeilIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::max(),
            .b = -0.0,
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::numeric_limits<int64_t>::max()}},
        SumFloorCeilIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::min(),
            .b = 0.0,
            .expected_bounds = {std::numeric_limits<int64_t>::min(),
                                std::numeric_limits<int64_t>::min()}},
        // Simple integers and fractions.
        SumFloorCeilIntDoubleTestCase{
            .a = 0, .b = 0.5, .expected_bounds = {0, 1}},
        SumFloorCeilIntDoubleTestCase{
            .a = 0, .b = -0.5, .expected_bounds = {-1, 0}},
        SumFloorCeilIntDoubleTestCase{
            .a = 3, .b = 1.5, .expected_bounds = {4, 5}},
        SumFloorCeilIntDoubleTestCase{
            .a = 3, .b = -1.5, .expected_bounds = {1, 2}},
        SumFloorCeilIntDoubleTestCase{
            .a = -3, .b = 1.5, .expected_bounds = {-2, -1}},
        SumFloorCeilIntDoubleTestCase{
            .a = -3, .b = -1.5, .expected_bounds = {-5, -4}},
        SumFloorCeilIntDoubleTestCase{
            .a = 3, .b = 2.0, .expected_bounds = {5, 5}},
        SumFloorCeilIntDoubleTestCase{
            .a = 3, .b = -2.0, .expected_bounds = {1, 1}},
        SumFloorCeilIntDoubleTestCase{
            .a = -3, .b = -2.0, .expected_bounds = {-5, -5}},
        // Tiny magnitudes (0 < |b| < 1, including subnormals and < 2^-128).
        SumFloorCeilIntDoubleTestCase{
            .a = 0,
            .b = std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {0, 1}},
        SumFloorCeilIntDoubleTestCase{
            .a = 0,
            .b = -std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {-1, 0}},
        SumFloorCeilIntDoubleTestCase{
            .a = 5,
            .b = std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {5, 6}},
        SumFloorCeilIntDoubleTestCase{
            .a = 5,
            .b = -std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {4, 5}},
        SumFloorCeilIntDoubleTestCase{
            .a = -5,
            .b = std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {-5, -4}},
        SumFloorCeilIntDoubleTestCase{
            .a = -5,
            .b = -std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {-6, -5}},
        SumFloorCeilIntDoubleTestCase{
            .a = 0, .b = std::ldexp(1.0, -200), .expected_bounds = {0, 1}},
        SumFloorCeilIntDoubleTestCase{
            .a = 0, .b = -std::ldexp(1.0, -200), .expected_bounds = {-1, 0}},
        SumFloorCeilIntDoubleTestCase{
            .a = 0, .b = std::nextafter(1.0, 0.0), .expected_bounds = {0, 1}},
        SumFloorCeilIntDoubleTestCase{
            .a = 0, .b = -std::nextafter(1.0, 0.0), .expected_bounds = {-1, 0}},
        // High-precision integers (> 53 bits, not representable in double).
        SumFloorCeilIntDoubleTestCase{.a = (int64_t{1} << 53) + 1,
                                      .b = -std::ldexp(1.0, 53),
                                      .expected_bounds = {1, 1}},
        SumFloorCeilIntDoubleTestCase{
            .a = (int64_t{1} << 53) + 1,
            .b = 0.5,
            .expected_bounds = {(int64_t{1} << 53) + 1,
                                (int64_t{1} << 53) + 2}},
        SumFloorCeilIntDoubleTestCase{
            .a = (int64_t{1} << 53) + 1,
            .b = -0.5,
            .expected_bounds = {int64_t{1} << 53, (int64_t{1} << 53) + 1}},
        SumFloorCeilIntDoubleTestCase{
            .a = -((int64_t{1} << 53) + 1),
            .b = 0.5,
            .expected_bounds = {-((int64_t{1} << 53) + 1),
                                -(int64_t{1} << 53)}},
        // Boundaries and cancellations near kMaxInt and kMinInt.
        SumFloorCeilIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::max(),
            .b = -0.5,
            .expected_bounds = {std::numeric_limits<int64_t>::max() - 1,
                                std::numeric_limits<int64_t>::max()}},
        SumFloorCeilIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::max(),
            .b = -std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {std::numeric_limits<int64_t>::max() - 1,
                                std::numeric_limits<int64_t>::max()}},
        SumFloorCeilIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::max(),
            .b = std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        SumFloorCeilIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::max(),
            .b = 0.5,
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        SumFloorCeilIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::max() - 1,
            .b = 1.5,
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        SumFloorCeilIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::min(),
            .b = 0.5,
            .expected_bounds = {std::numeric_limits<int64_t>::min(),
                                std::numeric_limits<int64_t>::min() + 1}},
        SumFloorCeilIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::min(),
            .b = std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {std::numeric_limits<int64_t>::min(),
                                std::numeric_limits<int64_t>::min() + 1}},
        SumFloorCeilIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::min() + 2,
            .b = -1.5,
            .expected_bounds = {std::numeric_limits<int64_t>::min(),
                                std::numeric_limits<int64_t>::min() + 1}},
        SumFloorCeilIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::min(),
            .b = -std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {std::nullopt,
                                std::numeric_limits<int64_t>::min()}},
        SumFloorCeilIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::min(),
            .b = -0.5,
            .expected_bounds = {std::nullopt,
                                std::numeric_limits<int64_t>::min()}},
        SumFloorCeilIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::min() + 1,
            .b = -1.5,
            .expected_bounds = {std::nullopt,
                                std::numeric_limits<int64_t>::min()}},
        SumFloorCeilIntDoubleTestCase{
            .a = 0,
            .b = -std::ldexp(1.0, 63),
            .expected_bounds = {std::numeric_limits<int64_t>::min(),
                                std::numeric_limits<int64_t>::min()}},
        SumFloorCeilIntDoubleTestCase{
            .a = -1,
            .b = -std::ldexp(1.0, 63),
            .expected_bounds = {std::nullopt,
                                std::numeric_limits<int64_t>::min()}},
        SumFloorCeilIntDoubleTestCase{
            .a = 0,
            .b = std::ldexp(1.0, 63),
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        SumFloorCeilIntDoubleTestCase{
            .a = -1,
            .b = std::ldexp(1.0, 63),
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::numeric_limits<int64_t>::max()}},
        SumFloorCeilIntDoubleTestCase{.a = std::numeric_limits<int64_t>::min(),
                                      .b = std::ldexp(1.0, 63),
                                      .expected_bounds = {0, 0}},
        SumFloorCeilIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::min(),
            .b = std::nextafter(std::ldexp(1.0, 64), 0.0),
            .expected_bounds = {std::numeric_limits<int64_t>::max() - 2047,
                                std::numeric_limits<int64_t>::max() - 2047}},
        SumFloorCeilIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::max(),
            .b = -std::nextafter(std::ldexp(1.0, 64), 0.0),
            .expected_bounds = {std::numeric_limits<int64_t>::min() + 2047,
                                std::numeric_limits<int64_t>::min() + 2047}},
        // Huge doubles (|b| >= 2^64).
        SumFloorCeilIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::min(),
            .b = std::ldexp(1.0, 64),
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        SumFloorCeilIntDoubleTestCase{
            .a = std::numeric_limits<int64_t>::max(),
            .b = -std::ldexp(1.0, 64),
            .expected_bounds = {std::nullopt,
                                std::numeric_limits<int64_t>::min()}},
        SumFloorCeilIntDoubleTestCase{
            .a = 0,
            .b = 1e100,
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        SumFloorCeilIntDoubleTestCase{
            .a = 0,
            .b = -1e100,
            .expected_bounds = {std::nullopt,
                                std::numeric_limits<int64_t>::min()}},
        SumFloorCeilIntDoubleTestCase{
            .a = 0,
            .b = std::numeric_limits<double>::max(),
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        SumFloorCeilIntDoubleTestCase{
            .a = 0,
            .b = -std::numeric_limits<double>::max(),
            .expected_bounds = {std::nullopt,
                                std::numeric_limits<int64_t>::min()}}));

struct SumFloorCeilDoubleDoubleTestCase {
  double a;
  double b;
  std::pair<std::optional<int64_t>, std::optional<int64_t>> expected_bounds;
};

using SumFloorCeilDoubleDoubleTest =
    testing::TestWithParam<SumFloorCeilDoubleDoubleTestCase>;

TEST_P(SumFloorCeilDoubleDoubleTest, FloorAndCeilMatchExpected) {
  const auto param = GetParam();
  EXPECT_EQ(SumFloorCeil(param.a, param.b), param.expected_bounds);
  EXPECT_EQ(SumFloorCeil(param.b, param.a), param.expected_bounds);
}

INSTANTIATE_TEST_SUITE_P(
    Values, SumFloorCeilDoubleDoubleTest,
    testing::Values(
        // Zeros (+0.0 and -0.0).
        SumFloorCeilDoubleDoubleTestCase{
            .a = 0.0, .b = 0.0, .expected_bounds = {0, 0}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = -0.0, .b = -0.0, .expected_bounds = {0, 0}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = -0.0, .b = 3.5, .expected_bounds = {3, 4}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = -3.5, .b = 0.0, .expected_bounds = {-4, -3}},
        // Simple exact and fractional sums.
        SumFloorCeilDoubleDoubleTestCase{
            .a = 1.5, .b = 2.5, .expected_bounds = {4, 4}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = -1.5, .b = -2.5, .expected_bounds = {-4, -4}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = 1.25, .b = 2.5, .expected_bounds = {3, 4}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = -1.25, .b = -2.5, .expected_bounds = {-4, -3}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = -1.25, .b = 2.5, .expected_bounds = {1, 2}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = 1.25, .b = -2.5, .expected_bounds = {-2, -1}},
        // Subnormals and large exponent gaps (both exp_diff <= 70 and > 70).
        SumFloorCeilDoubleDoubleTestCase{
            .a = std::numeric_limits<double>::denorm_min(),
            .b = std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {0, 1}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = -std::numeric_limits<double>::denorm_min(),
            .b = -std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {-1, 0}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = std::numeric_limits<double>::denorm_min(),
            .b = -std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {0, 0}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = 1.0,
            .b = std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {1, 2}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = 1.0,
            .b = -std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {0, 1}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = -1.0,
            .b = std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {-1, 0}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = -1.0,
            .b = -std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {-2, -1}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = 1.5,
            .b = std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {1, 2}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = 1.5,
            .b = -std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {1, 2}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = -1.5,
            .b = std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {-2, -1}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = -1.5,
            .b = -std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {-2, -1}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = std::ldexp(1.0, 55),
            .b = std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {int64_t{1} << 55, (int64_t{1} << 55) + 1}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = std::ldexp(1.0, 55),
            .b = -std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {(int64_t{1} << 55) - 1, int64_t{1} << 55}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = -std::ldexp(1.0, 55),
            .b = std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {-(int64_t{1} << 55), -(int64_t{1} << 55) + 1}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = -std::ldexp(1.0, 55),
            .b = -std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {-(int64_t{1} << 55) - 1, -(int64_t{1} << 55)}},
        // Transition across exp_diff == 70 and exp_diff == 71.
        SumFloorCeilDoubleDoubleTestCase{
            .a = std::ldexp(1.0, 52),
            .b = std::ldexp(1.0, -18),
            .expected_bounds = {int64_t{1} << 52, (int64_t{1} << 52) + 1}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = std::ldexp(1.0, 52),
            .b = -std::ldexp(1.0, -18),
            .expected_bounds = {(int64_t{1} << 52) - 1, int64_t{1} << 52}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = std::ldexp(1.0, 52),
            .b = std::ldexp(1.0, -19),
            .expected_bounds = {int64_t{1} << 52, (int64_t{1} << 52) + 1}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = std::ldexp(1.0, 52),
            .b = -std::ldexp(1.0, -19),
            .expected_bounds = {(int64_t{1} << 52) - 1, int64_t{1} << 52}},
        // High-precision sums (> 53 significant bits) and huge cancellations.
        SumFloorCeilDoubleDoubleTestCase{
            .a = std::ldexp(1.0, 60),
            .b = 123.25,
            .expected_bounds = {(int64_t{1} << 60) + 123,
                                (int64_t{1} << 60) + 124}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = -std::ldexp(1.0, 60),
            .b = -123.25,
            .expected_bounds = {-(int64_t{1} << 60) - 124,
                                -(int64_t{1} << 60) - 123}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = 1e100, .b = -1e100, .expected_bounds = {0, 0}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = std::numeric_limits<double>::max(),
            .b = -std::numeric_limits<double>::max(),
            .expected_bounds = {0, 0}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = std::ldexp(1.0, 100),
            .b = -FastStepDown(std::ldexp(1.0, 100)),
            .expected_bounds = {int64_t{1} << 47, int64_t{1} << 47}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = -std::ldexp(1.0, 100),
            .b = FastStepDown(std::ldexp(1.0, 100)),
            .expected_bounds = {-(int64_t{1} << 47), -(int64_t{1} << 47)}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = std::ldexp(1.0, 52),
            .b = -FastStepDown(std::ldexp(1.0, 52)),
            .expected_bounds = {0, 1}},
        // Boundaries near kMaxInt (2^63 - 1) and kMinInt (-2^63).
        SumFloorCeilDoubleDoubleTestCase{
            .a = std::ldexp(1.0, 63),
            .b = -1.5,
            .expected_bounds = {std::numeric_limits<int64_t>::max() - 1,
                                std::numeric_limits<int64_t>::max()}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = std::ldexp(1.0, 63),
            .b = -1.0,
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::numeric_limits<int64_t>::max()}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = std::ldexp(1.0, 63),
            .b = -0.5,
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = std::ldexp(1.0, 63),
            .b = -std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = std::nextafter(std::ldexp(1.0, 63), 0.0),
            .b = 1023.0,
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::numeric_limits<int64_t>::max()}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = std::nextafter(std::ldexp(1.0, 63), 0.0),
            .b = 1023.5,
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = -std::ldexp(1.0, 63),
            .b = 1.0,
            .expected_bounds = {std::numeric_limits<int64_t>::min() + 1,
                                std::numeric_limits<int64_t>::min() + 1}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = -std::ldexp(1.0, 63),
            .b = 0.5,
            .expected_bounds = {std::numeric_limits<int64_t>::min(),
                                std::numeric_limits<int64_t>::min() + 1}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = -std::ldexp(1.0, 63),
            .b = std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {std::numeric_limits<int64_t>::min(),
                                std::numeric_limits<int64_t>::min() + 1}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = -std::nextafter(std::ldexp(1.0, 63), 0.0),
            .b = -1024.0,
            .expected_bounds = {std::numeric_limits<int64_t>::min(),
                                std::numeric_limits<int64_t>::min()}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = -std::ldexp(1.0, 62),
            .b = -std::ldexp(1.0, 62),
            .expected_bounds = {std::numeric_limits<int64_t>::min(),
                                std::numeric_limits<int64_t>::min()}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = -std::ldexp(1.0, 63),
            .b = -std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {std::nullopt,
                                std::numeric_limits<int64_t>::min()}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = -std::ldexp(1.0, 63),
            .b = -0.5,
            .expected_bounds = {std::nullopt,
                                std::numeric_limits<int64_t>::min()}},
        // Overflows and underflows (|a| >= 2^64).
        SumFloorCeilDoubleDoubleTestCase{
            .a = std::ldexp(1.0, 64),
            .b = 1.0,
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = std::ldexp(1.0, 64),
            .b = std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = -std::ldexp(1.0, 64),
            .b = -1.0,
            .expected_bounds = {std::nullopt,
                                std::numeric_limits<int64_t>::min()}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = -std::ldexp(1.0, 64),
            .b = -std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {std::nullopt,
                                std::numeric_limits<int64_t>::min()}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = std::numeric_limits<double>::max(),
            .b = std::numeric_limits<double>::max(),
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        SumFloorCeilDoubleDoubleTestCase{
            .a = -std::numeric_limits<double>::max(),
            .b = -std::numeric_limits<double>::max(),
            .expected_bounds = {std::nullopt,
                                std::numeric_limits<int64_t>::min()}}));

struct Int64DoubleBoundsTestCase {
  int64_t n;
  std::pair<double, double> expected_bounds;
};

using Int64DoubleBoundsTest = testing::TestWithParam<Int64DoubleBoundsTestCase>;

TEST_P(Int64DoubleBoundsTest, Pos) {
  const auto param = GetParam();
  EXPECT_EQ(Int64DoubleBounds(param.n), param.expected_bounds);
}

TEST_P(Int64DoubleBoundsTest, Neg) {
  const auto param = GetParam();
  const auto neg_bounds = std::make_pair(-param.expected_bounds.second,
                                         -param.expected_bounds.first);
  EXPECT_EQ(Int64DoubleBounds(-param.n), neg_bounds);
}

INSTANTIATE_TEST_SUITE_P(
    Values, Int64DoubleBoundsTest,
    testing::Values(
        Int64DoubleBoundsTestCase{.n = 0, .expected_bounds = {0.0, 0.0}},
        Int64DoubleBoundsTestCase{.n = 1, .expected_bounds = {1.0, 1.0}},
        Int64DoubleBoundsTestCase{.n = 42, .expected_bounds = {42.0, 42.0}},
        Int64DoubleBoundsTestCase{
            .n = (int64_t{1} << 53) - 1,
            .expected_bounds = {static_cast<double>((int64_t{1} << 53) - 1),
                                static_cast<double>((int64_t{1} << 53) - 1)}},
        Int64DoubleBoundsTestCase{
            .n = int64_t{1} << 53,
            .expected_bounds = {std::ldexp(1.0, 53), std::ldexp(1.0, 53)}},
        Int64DoubleBoundsTestCase{
            .n = (int64_t{1} << 53) + 1,
            .expected_bounds = {std::ldexp(1.0, 53),
                                std::nextafter(std::ldexp(1.0, 53), kInf)}},
        Int64DoubleBoundsTestCase{
            .n = int64_t{1} << 60,
            .expected_bounds = {std::ldexp(1.0, 60), std::ldexp(1.0, 60)}},
        Int64DoubleBoundsTestCase{
            .n = (int64_t{1} << 60) + (int64_t{1} << 30),
            .expected_bounds = {std::ldexp(1.0, 60) + std::ldexp(1.0, 30),
                                std::ldexp(1.0, 60) + std::ldexp(1.0, 30)}},
        Int64DoubleBoundsTestCase{
            .n = (int64_t{1} << 60) + 1,
            .expected_bounds = {std::ldexp(1.0, 60),
                                std::nextafter(std::ldexp(1.0, 60), kInf)}},
        Int64DoubleBoundsTestCase{
            .n = std::numeric_limits<int64_t>::max(),
            .expected_bounds = {std::nextafter(std::ldexp(1.0, 63), 0.0),
                                std::ldexp(1.0, 63)}}));

struct QuotientBoundsTestCase {
  double a;
  double b;
  std::pair<double, double> expected_bounds;
};

using QuotientBoundsTest = testing::TestWithParam<QuotientBoundsTestCase>;

TEST_P(QuotientBoundsTest, PosPos) {
  const auto param = GetParam();
  EXPECT_EQ(QuotientBounds(param.a, param.b), param.expected_bounds);
}

TEST_P(QuotientBoundsTest, PosNeg) {
  const auto param = GetParam();
  const auto neg_bounds = std::make_pair(-param.expected_bounds.second,
                                         -param.expected_bounds.first);
  EXPECT_EQ(QuotientBounds(param.a, -param.b), neg_bounds);
}

TEST_P(QuotientBoundsTest, NegPos) {
  const auto param = GetParam();
  const auto neg_bounds = std::make_pair(-param.expected_bounds.second,
                                         -param.expected_bounds.first);
  EXPECT_EQ(QuotientBounds(-param.a, param.b), neg_bounds);
}

TEST_P(QuotientBoundsTest, NegNeg) {
  const auto param = GetParam();
  EXPECT_EQ(QuotientBounds(-param.a, -param.b), param.expected_bounds);
}

// The expected bounds that are not exact are written as hexadecimal literals so
// that they do not depend on the rounding of the division under test.
INSTANTIATE_TEST_SUITE_P(
    Values, QuotientBoundsTest,
    testing::Values(
        // Exact quotients.
        QuotientBoundsTestCase{
            .a = 0.0, .b = 3.0, .expected_bounds = {0.0, 0.0}},
        QuotientBoundsTestCase{
            .a = 6.0, .b = 3.0, .expected_bounds = {2.0, 2.0}},
        QuotientBoundsTestCase{
            .a = 1.0, .b = 4.0, .expected_bounds = {0.25, 0.25}},
        QuotientBoundsTestCase{
            .a = 3.75, .b = 2.5, .expected_bounds = {1.5, 1.5}},
        QuotientBoundsTestCase{
            .a = std::ldexp(3.75, 100),
            .b = std::ldexp(2.5, -400),
            .expected_bounds = {std::ldexp(1.5, 500), std::ldexp(1.5, 500)}},
        QuotientBoundsTestCase{
            .a = 4 * std::numeric_limits<double>::denorm_min(),
            .b = 2.0,
            .expected_bounds = {2 * std::numeric_limits<double>::denorm_min(),
                                2 * std::numeric_limits<double>::denorm_min()}},
        // The double `1.0 / 3.0` is below 1/3.
        QuotientBoundsTestCase{
            .a = 1.0,
            .b = 3.0,
            .expected_bounds = {0x1.5555555555555p-2, 0x1.5555555555556p-2}},
        // The double `1.0 / 10.0` is above 1/10.
        QuotientBoundsTestCase{
            .a = 1.0,
            .b = 10.0,
            .expected_bounds = {0x1.9999999999999p-4, 0x1.999999999999ap-4}},
        // The quotient of the doubles 0.3 and 0.1 is below 3.
        QuotientBoundsTestCase{
            .a = 0.3, .b = 0.1, .expected_bounds = {0x1.7ffffffffffffp+1, 3.0}},
        // The double `q = max / 3.0` is above max/3 and `q * 3.0` is above max.
        QuotientBoundsTestCase{.a = std::numeric_limits<double>::max(),
                               .b = 3.0,
                               .expected_bounds = {0x1.5555555555554p+1022,
                                                   0x1.5555555555555p+1022}},
        QuotientBoundsTestCase{
            .a = std::numeric_limits<double>::max(),
            .b = std::nextafter(std::numeric_limits<double>::max(), 0.0),
            .expected_bounds = {1.0, std::nextafter(1.0, 2.0)}},
        // The quotient is too large to be representable.
        QuotientBoundsTestCase{
            .a = std::numeric_limits<double>::max(),
            .b = 0.5,
            .expected_bounds = {std::numeric_limits<double>::max(), kInf}},
        QuotientBoundsTestCase{
            .a = std::numeric_limits<double>::max(),
            .b = std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {std::numeric_limits<double>::max(), kInf}},
        // The quotient is too small to be representable.
        QuotientBoundsTestCase{
            .a = std::numeric_limits<double>::denorm_min(),
            .b = 4.0,
            .expected_bounds = {0.0,
                                std::numeric_limits<double>::denorm_min()}},
        QuotientBoundsTestCase{
            .a = std::numeric_limits<double>::denorm_min(),
            .b = 2.0,
            .expected_bounds = {0.0,
                                std::numeric_limits<double>::denorm_min()}},
        QuotientBoundsTestCase{
            .a = std::numeric_limits<double>::denorm_min(),
            .b = std::numeric_limits<double>::max(),
            .expected_bounds = {0.0,
                                std::numeric_limits<double>::denorm_min()}},
        // Subnormal quotients.
        QuotientBoundsTestCase{
            .a = 3 * std::numeric_limits<double>::denorm_min(),
            .b = 2.0,
            .expected_bounds = {std::numeric_limits<double>::denorm_min(),
                                2 * std::numeric_limits<double>::denorm_min()}},
        QuotientBoundsTestCase{.a = std::numeric_limits<double>::min(),
                               .b = 3.0,
                               .expected_bounds = {0x0.5555555555555p-1022,
                                                   0x0.5555555555556p-1022}},
        // Unit divisor (b == +-1.0 fast path).
        QuotientBoundsTestCase{
            .a = 0.0, .b = 1.0, .expected_bounds = {0.0, 0.0}},
        QuotientBoundsTestCase{
            .a = 3.75, .b = 1.0, .expected_bounds = {3.75, 3.75}},
        QuotientBoundsTestCase{
            .a = std::numeric_limits<double>::denorm_min(),
            .b = 1.0,
            .expected_bounds = {std::numeric_limits<double>::denorm_min(),
                                std::numeric_limits<double>::denorm_min()}},
        QuotientBoundsTestCase{
            .a = std::numeric_limits<double>::max(),
            .b = 1.0,
            .expected_bounds = {std::numeric_limits<double>::max(),
                                std::numeric_limits<double>::max()}},
        // Infinite dividend.
        QuotientBoundsTestCase{
            .a = kInf, .b = 1.0, .expected_bounds = {kInf, kInf}},
        QuotientBoundsTestCase{
            .a = kInf, .b = 3.0, .expected_bounds = {kInf, kInf}},
        QuotientBoundsTestCase{.a = kInf,
                               .b = std::numeric_limits<double>::denorm_min(),
                               .expected_bounds = {kInf, kInf}},
        QuotientBoundsTestCase{.a = kInf,
                               .b = std::numeric_limits<double>::max(),
                               .expected_bounds = {kInf, kInf}}));

struct QuotientFloorCeilTestCase {
  double a;
  double b;
  std::pair<std::optional<int64_t>, std::optional<int64_t>> expected_bounds;
};

using QuotientFloorCeilTest = testing::TestWithParam<QuotientFloorCeilTestCase>;

void CheckQuotientFloorCeilContract(
    double a, double b,
    const std::pair<std::optional<int64_t>, std::optional<int64_t>>& res) {
  const auto [fl, cl] = res;
  ASSERT_TRUE(fl.has_value() || cl.has_value());
  if (!std::isfinite(a)) {
    const bool pos = (a > 0.0) == (b > 0.0);
    if (pos) {
      EXPECT_EQ(fl, std::numeric_limits<int64_t>::max());
      EXPECT_EQ(cl, std::nullopt);
    } else {
      EXPECT_EQ(fl, std::nullopt);
      EXPECT_EQ(cl, std::numeric_limits<int64_t>::min());
    }
    return;
  }
  const double a_norm = b < 0.0 ? -a : a;
  const double b_pos = b < 0.0 ? -b : b;
  if (fl.has_value() && cl.has_value()) {
    if (*fl == *cl) {
      EXPECT_EQ(TightSum().Add(a_norm).AddProd(-b_pos, *fl) <=> 0.0,
                std::strong_ordering::equal);
    } else {
      EXPECT_EQ(*fl + 1, *cl);
      EXPECT_EQ(TightSum().Add(a_norm).AddProd(-b_pos, *fl) <=> 0.0,
                std::strong_ordering::greater);
      EXPECT_EQ(TightSum().Add(a_norm).AddProd(-b_pos, *cl) <=> 0.0,
                std::strong_ordering::less);
    }
  } else if (fl.has_value()) {
    EXPECT_EQ(*fl, std::numeric_limits<int64_t>::max());
    EXPECT_EQ(TightSum().Add(a_norm).AddProd(-b_pos, *fl) <=> 0.0,
              std::strong_ordering::greater);
  } else {
    EXPECT_EQ(*cl, std::numeric_limits<int64_t>::min());
    EXPECT_EQ(TightSum().Add(a_norm).AddProd(-b_pos, *cl) <=> 0.0,
              std::strong_ordering::less);
  }
}

std::pair<std::optional<int64_t>, std::optional<int64_t>> NegateFloorCeil(
    const std::pair<std::optional<int64_t>, std::optional<int64_t>>& bounds) {
  constexpr int64_t kMin = std::numeric_limits<int64_t>::min();
  constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
  if (!bounds.first.has_value()) return {kMax, std::nullopt};
  if (!bounds.second.has_value()) return {std::nullopt, kMin};
  if (*bounds.first == kMin && *bounds.second == kMin) {
    return {kMax, std::nullopt};
  }
  return {-*bounds.second, -*bounds.first};
}

TEST_P(QuotientFloorCeilTest, PosPos) {
  const auto param = GetParam();
  const auto res = QuotientFloorCeil(param.a, param.b);
  EXPECT_EQ(res, param.expected_bounds);
  CheckQuotientFloorCeilContract(param.a, param.b, res);
}

TEST_P(QuotientFloorCeilTest, NegNeg) {
  const auto param = GetParam();
  const auto res = QuotientFloorCeil(-param.a, -param.b);
  EXPECT_EQ(res, param.expected_bounds);
  CheckQuotientFloorCeilContract(-param.a, -param.b, res);
}

TEST_P(QuotientFloorCeilTest, NegatedSign) {
  const auto param = GetParam();
  // Skip positive quotients that saturate above kMax where -a/b can equal kMin
  // exactly (tested separately below).
  if (!param.expected_bounds.second.has_value()) return;
  const auto expected_neg = NegateFloorCeil(param.expected_bounds);
  const auto res_pos_neg = QuotientFloorCeil(param.a, -param.b);
  EXPECT_EQ(res_pos_neg, expected_neg);
  CheckQuotientFloorCeilContract(param.a, -param.b, res_pos_neg);
  const auto res_neg_pos = QuotientFloorCeil(-param.a, param.b);
  EXPECT_EQ(res_neg_pos, expected_neg);
  CheckQuotientFloorCeilContract(-param.a, param.b, res_neg_pos);
}

INSTANTIATE_TEST_SUITE_P(
    Values, QuotientFloorCeilTest,
    testing::Values(
        // Exact integer quotients and zeros.
        QuotientFloorCeilTestCase{
            .a = 0.0, .b = 3.0, .expected_bounds = {0, 0}},
        QuotientFloorCeilTestCase{
            .a = -0.0, .b = 3.0, .expected_bounds = {0, 0}},
        QuotientFloorCeilTestCase{
            .a = 6.0, .b = 3.0, .expected_bounds = {2, 2}},
        QuotientFloorCeilTestCase{
            .a = 1.0, .b = 0.5, .expected_bounds = {2, 2}},
        QuotientFloorCeilTestCase{
            .a = 3.75, .b = 1.25, .expected_bounds = {3, 3}},
        QuotientFloorCeilTestCase{.a = std::nextafter(1.0, 2.0),
                                  .b = std::nextafter(1.0, 2.0),
                                  .expected_bounds = {1, 1}},
        QuotientFloorCeilTestCase{.a = std::numeric_limits<double>::max(),
                                  .b = std::numeric_limits<double>::max(),
                                  .expected_bounds = {1, 1}},
        QuotientFloorCeilTestCase{
            .a = std::numeric_limits<double>::denorm_min(),
            .b = std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {1, 1}},
        QuotientFloorCeilTestCase{
            .a = std::numeric_limits<double>::min(),
            .b = std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {int64_t{1} << 52, int64_t{1} << 52}},
        // Decimal approximation: fl(0.5 / 0.1) == 5.0, exact 0.5 / 0.1 < 5.
        QuotientFloorCeilTestCase{
            .a = 0.5, .b = 0.1, .expected_bounds = {4, 5}},
        QuotientFloorCeilTestCase{
            .a = 0.3, .b = 0.1, .expected_bounds = {2, 3}},
        QuotientFloorCeilTestCase{
            .a = 0.6, .b = 0.1, .expected_bounds = {5, 6}},
        QuotientFloorCeilTestCase{.a = std::ldexp(0.5, -500),
                                  .b = std::ldexp(0.1, -500),
                                  .expected_bounds = {4, 5}},
        // Fractional and underflowing quotients in (0, 1).
        QuotientFloorCeilTestCase{
            .a = 1.0, .b = 3.0, .expected_bounds = {0, 1}},
        QuotientFloorCeilTestCase{
            .a = std::nextafter(1.0, 0.0), .b = 1.0, .expected_bounds = {0, 1}},
        QuotientFloorCeilTestCase{
            .a = std::nextafter(std::numeric_limits<double>::min(), 0.0),
            .b = std::numeric_limits<double>::min(),
            .expected_bounds = {0, 1}},
        QuotientFloorCeilTestCase{
            .a = std::numeric_limits<double>::denorm_min(),
            .b = 2.0,
            .expected_bounds = {0, 1}},
        QuotientFloorCeilTestCase{
            .a = std::numeric_limits<double>::denorm_min(),
            .b = std::numeric_limits<double>::max(),
            .expected_bounds = {0, 1}},
        QuotientFloorCeilTestCase{
            .a = std::nextafter(std::numeric_limits<double>::max(), 0.0),
            .b = std::numeric_limits<double>::max(),
            .expected_bounds = {0, 1}},
        QuotientFloorCeilTestCase{
            .a = std::numeric_limits<double>::max(),
            .b = std::nextafter(std::numeric_limits<double>::max(), 0.0),
            .expected_bounds = {1, 2}},
        // Huge and tiny matching magnitudes.
        QuotientFloorCeilTestCase{.a = std::ldexp(3.0, 1000),
                                  .b = std::ldexp(1.5, 999),
                                  .expected_bounds = {4, 4}},
        QuotientFloorCeilTestCase{.a = std::ldexp(1.0, -1000),
                                  .b = std::ldexp(1.0, -1002),
                                  .expected_bounds = {4, 4}},
        QuotientFloorCeilTestCase{.a = std::ldexp(1.0, -1000),
                                  .b = std::ldexp(3.0, -1003),
                                  .expected_bounds = {2, 3}},
        // Around 2^53 (including non-double integers and ulp > 1).
        QuotientFloorCeilTestCase{
            .a = std::ldexp(1.0, 53) - 1.0,
            .b = std::nextafter(1.0, 0.0),
            .expected_bounds = {int64_t{1} << 53, int64_t{1} << 53}},
        QuotientFloorCeilTestCase{.a = std::ldexp(1.0, 53),
                                  .b = std::nextafter(1.0, 0.0),
                                  .expected_bounds = {(int64_t{1} << 53) + 1,
                                                      (int64_t{1} << 53) + 2}},
        QuotientFloorCeilTestCase{.a = 3.0 * std::ldexp(1.0, 52) + 2.0,
                                  .b = 1.5,
                                  .expected_bounds = {(int64_t{1} << 53) + 1,
                                                      (int64_t{1} << 53) + 2}},
        QuotientFloorCeilTestCase{.a = 3.0 * std::ldexp(1.0, 52) + 4.0,
                                  .b = 1.5,
                                  .expected_bounds = {(int64_t{1} << 53) + 2,
                                                      (int64_t{1} << 53) + 3}},
        QuotientFloorCeilTestCase{.a = 3.0 * std::ldexp(1.0, 54) + 8.0,
                                  .b = 3.0,
                                  .expected_bounds = {(int64_t{1} << 54) + 2,
                                                      (int64_t{1} << 54) + 3}},
        QuotientFloorCeilTestCase{
            .a = std::ldexp(1.0, 62),
            .b = 3.0,
            .expected_bounds = {int64_t{1537228672809129301},
                                int64_t{1537228672809129302}}},
        // Near and past +/-2^63.
        QuotientFloorCeilTestCase{
            .a = std::nextafter(std::ldexp(1.0, 63), 0.0),
            .b = 1.0,
            .expected_bounds = {std::numeric_limits<int64_t>::max() - 1023,
                                std::numeric_limits<int64_t>::max() - 1023}},
        QuotientFloorCeilTestCase{
            .a = std::ldexp(1.0, 63),
            .b = std::nextafter(1.0, 2.0),
            .expected_bounds = {std::numeric_limits<int64_t>::max() - 2047,
                                std::numeric_limits<int64_t>::max() - 2046}},
        QuotientFloorCeilTestCase{
            .a = std::ldexp(1.0, 63),
            .b = 1.0,
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        QuotientFloorCeilTestCase{
            .a = std::nextafter(std::ldexp(1.0, 63), 0.0),
            .b = std::nextafter(1.0, 0.0),
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        QuotientFloorCeilTestCase{
            .a = std::ldexp(1.0, 63),
            .b = 0.5,
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        QuotientFloorCeilTestCase{
            .a = std::ldexp(1.0, 64),
            .b = 0.5,
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        QuotientFloorCeilTestCase{
            .a = std::numeric_limits<double>::max(),
            .b = 0.5,
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        QuotientFloorCeilTestCase{
            .a = std::numeric_limits<double>::max(),
            .b = std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        // Infinite dividend.
        QuotientFloorCeilTestCase{
            .a = kInf,
            .b = 3.0,
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}},
        QuotientFloorCeilTestCase{
            .a = kInf,
            .b = std::numeric_limits<double>::denorm_min(),
            .expected_bounds = {std::numeric_limits<int64_t>::max(),
                                std::nullopt}}));

TEST(QuotientFloorCeilBoundaryTest, Int64MinAndNegativeOverflow) {
  constexpr int64_t kMin = std::numeric_limits<int64_t>::min();
  constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
  const double two_63 = std::ldexp(1.0, 63);
  const auto min_pair =
      std::make_pair(std::make_optional(kMin), std::make_optional(kMin));
  const auto under_pair =
      std::make_pair(std::optional<int64_t>{}, std::make_optional(kMin));
  const auto over_pair =
      std::make_pair(std::make_optional(kMax), std::optional<int64_t>{});

  EXPECT_EQ(QuotientFloorCeil(-two_63, 1.0), min_pair);
  EXPECT_EQ(QuotientFloorCeil(two_63, -1.0), min_pair);
  EXPECT_EQ(
      QuotientFloorCeil(-std::nextafter(two_63, 0.0), std::nextafter(1.0, 0.0)),
      min_pair);
  EXPECT_EQ(
      QuotientFloorCeil(std::ldexp(std::numeric_limits<double>::min(), 11),
                        -std::numeric_limits<double>::denorm_min()),
      min_pair);
  EXPECT_EQ(QuotientFloorCeil(-two_63, std::nextafter(1.0, 0.0)), under_pair);
  EXPECT_EQ(QuotientFloorCeil(-std::nextafter(two_63, kInf), 1.0), under_pair);
  EXPECT_EQ(QuotientFloorCeil(-two_63, 0.5), under_pair);
  EXPECT_EQ(QuotientFloorCeil(-std::ldexp(1.0, 64), 0.5), under_pair);
  EXPECT_EQ(QuotientFloorCeil(std::numeric_limits<double>::max(), -0.5),
            under_pair);
  EXPECT_EQ(QuotientFloorCeil(-kInf, 3.0), under_pair);
  EXPECT_EQ(QuotientFloorCeil(kInf, -3.0), under_pair);
  EXPECT_EQ(QuotientFloorCeil(-kInf, -3.0), over_pair);
  EXPECT_EQ(QuotientFloorCeil(0.5 / 1.0, 0.1),
            std::make_pair(std::make_optional(int64_t{4}),
                           std::make_optional(int64_t{5})));
  ASSERT_EQ(0.5 / 0.1, 5.0);
}

TEST(TightSumTest, DefaultConstructedIsZero) {
  TightSum sum;

  EXPECT_EQ(sum.LooseBounds(), std::make_pair(0.0, 0.0));
  EXPECT_EQ(sum.LooseLowerBound(), 0.0);
  EXPECT_EQ(sum.LooseUpperBound(), 0.0);
  EXPECT_EQ(sum.TightBounds(), std::make_pair(0.0, 0.0));
  EXPECT_EQ(sum.TightLowerBound(), 0.0);
  EXPECT_EQ(sum.TightUpperBound(), 0.0);
  EXPECT_EQ(sum <=> 0.0, std::strong_ordering::equal);
  EXPECT_EQ(0.0 <=> sum, std::strong_ordering::equal);
  EXPECT_EQ(sum <=> -0.0, std::strong_ordering::equal);
  EXPECT_EQ(sum <=> 1.0, std::strong_ordering::less);
  EXPECT_EQ(1.0 <=> sum, std::strong_ordering::greater);
  EXPECT_EQ(sum <=> -1.0, std::strong_ordering::greater);
  EXPECT_EQ(-1.0 <=> sum, std::strong_ordering::less);
  EXPECT_EQ(sum <=> int64_t{0}, std::strong_ordering::equal);
  EXPECT_EQ(int64_t{0} <=> sum, std::strong_ordering::equal);
  EXPECT_EQ(sum <=> int64_t{1}, std::strong_ordering::less);
  EXPECT_EQ(int64_t{1} <=> sum, std::strong_ordering::greater);
  EXPECT_EQ(sum <=> int64_t{-1}, std::strong_ordering::greater);
  EXPECT_EQ(int64_t{-1} <=> sum, std::strong_ordering::less);
}

TEST(TightSumTest, AddProdSingleArgumentTypesAndChaining) {
  EXPECT_EQ(TightSum().Add(3.25).TightBounds(), std::make_pair(3.25, 3.25));
  EXPECT_EQ(TightSum().Add(int64_t{-42}).TightBounds(),
            std::make_pair(-42.0, -42.0));
  EXPECT_EQ(TightSum().Add(PowerOfTwo(0)).TightBounds(),
            std::make_pair(1.0, 1.0));
  EXPECT_EQ(TightSum().Add(PowerOfTwo(30)).TightBounds(),
            std::make_pair(std::ldexp(1.0, 30), std::ldexp(1.0, 30)));
  EXPECT_EQ(TightSum().Add(PowerOfTwo(-30)).TightBounds(),
            std::make_pair(std::ldexp(1.0, -30), std::ldexp(1.0, -30)));

  TightSum chained;
  chained.Add(1.5).Add(int64_t{-4}).Add(PowerOfTwo(3));
  EXPECT_EQ(chained.TightBounds(), std::make_pair(5.5, 5.5));
}

TEST(TightSumTest, AddProdTwoArgumentCombinations) {
  EXPECT_EQ(TightSum().AddProd(1.5, -2.5).TightBounds(),
            std::make_pair(-3.75, -3.75));

  TightSum mixed_int_double;
  mixed_int_double.AddProd(0.25, int64_t{12}).AddProd(int64_t{-2}, 1.5);
  EXPECT_EQ(mixed_int_double.TightBounds(), std::make_pair(0.0, 0.0));

  TightSum mixed_pow2;
  mixed_pow2.AddProd(3.0, PowerOfTwo(-2))
      .AddProd(int64_t{5}, PowerOfTwo(-2))
      .AddProd(PowerOfTwo(3), PowerOfTwo(-2));
  EXPECT_EQ(mixed_pow2.TightBounds(), std::make_pair(4.0, 4.0));

  // (2^50 + 1)^2 = 2^100 + 2^51 + 1, which requires >53 bits before
  // cancellation.
  const int64_t a = (int64_t{1} << 50) + 1;
  TightSum exact_int_prod;
  exact_int_prod.Add(-std::ldexp(1.0, 100))
      .AddProd(a, a)
      .Add(-std::ldexp(1.0, 51));
  EXPECT_LE(exact_int_prod.LooseLowerBound(), 1.0);
  EXPECT_GE(exact_int_prod.LooseUpperBound(), 1.0);
  EXPECT_EQ(exact_int_prod.TightBounds(), std::make_pair(1.0, 1.0));
}

TEST(TightSumTest, AddProdThreeOrMoreArgumentsWithoutOverflow) {
  TightSum sum;
  // 1.5 * (-3) * 16 = -72; 2.0 * 3.0 * 2 * 8 = 96; -72 + 96 = 24.
  sum.AddProd(1.5, int64_t{-3}, PowerOfTwo(4))
      .AddProd(2.0, 3.0, int64_t{2}, PowerOfTwo(3));

  EXPECT_EQ(sum.TightBounds(), std::make_pair(24.0, 24.0));
}

TEST(TightSumTest, AddProdThreeOrMoreArgumentsWithMantissaOverflow) {
  // (2^62 + 1)^3 = 2^186 + 3 * 2^124 + 3 * 2^62 + 1.
  // The product mantissa has 187 bits (> 128), exercising multi-limb
  // multiplication in MultiplyLastTerms.
  const int64_t a = (int64_t{1} << 62) + 1;

  TightSum pos_cube;
  pos_cube.AddProd(a, a, a)
      .Add(-std::ldexp(1.0, 186))
      .AddProd(int64_t{-3}, std::ldexp(1.0, 124))
      .AddProd(int64_t{-3}, std::ldexp(1.0, 62));
  EXPECT_EQ(pos_cube.TightBounds(), std::make_pair(1.0, 1.0));

  TightSum neg_cube;
  neg_cube.AddProd(a, -a, a)
      .Add(std::ldexp(1.0, 186))
      .AddProd(int64_t{3}, std::ldexp(1.0, 124))
      .AddProd(int64_t{3}, std::ldexp(1.0, 62));
  EXPECT_EQ(neg_cube.TightBounds(), std::make_pair(-1.0, -1.0));

  // (2^62 + 1)^5 = 2^310 + 5 * 2^248 + 10 * 2^186 + 10 * 2^124 + 5 * 2^62 + 1.
  // The product mantissa has 311 bits (> 256), exercising >= 3 limbs.
  TightSum fifth_power;
  fifth_power.AddProd(a, a, a, a, a)
      .Add(-std::ldexp(1.0, 310))
      .AddProd(int64_t{-5}, std::ldexp(1.0, 248))
      .AddProd(int64_t{-10}, std::ldexp(1.0, 186))
      .AddProd(int64_t{-10}, std::ldexp(1.0, 124))
      .AddProd(int64_t{-5}, std::ldexp(1.0, 62));
  EXPECT_EQ(fifth_power.TightBounds(), std::make_pair(1.0, 1.0));
}

TEST(TightSumTest, AddProdTenArgumentsWithDelayedMantissaOverflow) {
  // First 5 terms:
  //   (2^7 - 1)(2^7 + 1)(2^14 + 1)(2^28 + 1)(2^56 + 1) = 2^112 - 1,
  // whose 112-bit mantissa fits in 128 bits (handled by the fast path in
  // MultiplyLastTerm).
  // Remaining 5 terms:
  //   (2^31 - 1)(2^31 + 1)(2^62 + 1) * (2^62 - 1)(2^62 + 1) = (2^124 - 1)^2.
  // Whole product:
  //   (2^112 - 1)(2^124 - 1)^2
  //     = 2^360 - 2^248 - 2^237 + 2^125 + 2^112 - 1,
  // whose mantissa has 360 bits (> 300), exercising the transition from the
  // fast loop to multi-limb multiplication.
  TightSum sum;
  sum.AddProd((int64_t{1} << 7) - 1, (int64_t{1} << 7) + 1,
              (int64_t{1} << 14) + 1, (int64_t{1} << 28) + 1,
              (int64_t{1} << 56) + 1, (int64_t{1} << 31) - 1,
              (int64_t{1} << 31) + 1, (int64_t{1} << 62) + 1,
              (int64_t{1} << 62) - 1, (int64_t{1} << 62) + 1)
      .Add(-std::ldexp(1.0, 360))
      .Add(std::ldexp(1.0, 248))
      .Add(std::ldexp(1.0, 237))
      .Add(-std::ldexp(1.0, 125))
      .Add(-std::ldexp(1.0, 112));
  EXPECT_EQ(sum.TightBounds(), std::make_pair(-1.0, -1.0));
}

struct TightSumComparisonTestCase {
  std::vector<double> terms;
  double rhs;
  std::strong_ordering expected_ordering;
};

using TightSumComparisonTest =
    testing::TestWithParam<TightSumComparisonTestCase>;

TEST_P(TightSumComparisonTest, LValueAndRValueComparisons) {
  const auto& param = GetParam();
  TightSum sum;
  for (const double x : param.terms) {
    sum.Add(x);
  }
  const std::strong_ordering reversed_ordering = 0 <=> param.expected_ordering;

  // L-value comparisons on both sides.
  EXPECT_EQ(sum <=> param.rhs, param.expected_ordering);
  EXPECT_EQ(param.rhs <=> sum, reversed_ordering);

  // R-value comparisons on both sides.
  EXPECT_EQ(TightSumOf<double>(param.terms) <=> param.rhs,
            param.expected_ordering);
  EXPECT_EQ(param.rhs <=> TightSumOf<double>(param.terms), reversed_ordering);

  // Synthesized relational operators.
  EXPECT_EQ(sum == param.rhs,
            param.expected_ordering == std::strong_ordering::equal);
  EXPECT_EQ(sum != param.rhs,
            param.expected_ordering != std::strong_ordering::equal);
  EXPECT_EQ(param.rhs == sum,
            param.expected_ordering == std::strong_ordering::equal);
  EXPECT_EQ(param.rhs != sum,
            param.expected_ordering != std::strong_ordering::equal);
  EXPECT_EQ(sum < param.rhs,
            param.expected_ordering == std::strong_ordering::less);
  EXPECT_EQ(sum <= param.rhs,
            param.expected_ordering != std::strong_ordering::greater);
  EXPECT_EQ(sum > param.rhs,
            param.expected_ordering == std::strong_ordering::greater);
  EXPECT_EQ(sum >= param.rhs,
            param.expected_ordering != std::strong_ordering::less);
  EXPECT_EQ(param.rhs < sum, reversed_ordering == std::strong_ordering::less);
  EXPECT_EQ(param.rhs <= sum,
            reversed_ordering != std::strong_ordering::greater);
  EXPECT_EQ(param.rhs > sum,
            reversed_ordering == std::strong_ordering::greater);
  EXPECT_EQ(param.rhs >= sum, reversed_ordering != std::strong_ordering::less);
}

TEST_P(TightSumComparisonTest, NegatedComparisons) {
  const auto& param = GetParam();
  const std::vector<double> negated_terms = Negate(param.terms);
  const std::strong_ordering negated_ordering = 0 <=> param.expected_ordering;

  EXPECT_EQ(TightSumOf<double>(negated_terms) <=> -param.rhs, negated_ordering);
  EXPECT_EQ(-param.rhs <=> TightSumOf<double>(negated_terms),
            param.expected_ordering);
}

INSTANTIATE_TEST_SUITE_P(
    Values, TightSumComparisonTest,
    testing::Values(
        TightSumComparisonTestCase{
            .terms = {},
            .rhs = 0.0,
            .expected_ordering = std::strong_ordering::equal},
        TightSumComparisonTestCase{
            .terms = {},
            .rhs = 1.0,
            .expected_ordering = std::strong_ordering::less},
        TightSumComparisonTestCase{
            .terms = {1.0, 2.0},
            .rhs = 3.0,
            .expected_ordering = std::strong_ordering::equal},
        TightSumComparisonTestCase{
            .terms = {1.0, 2.0},
            .rhs = std::nextafter(3.0, 0.0),
            .expected_ordering = std::strong_ordering::greater},
        TightSumComparisonTestCase{
            .terms = {1.0, 2.0},
            .rhs = std::nextafter(3.0, kInf),
            .expected_ordering = std::strong_ordering::less},
        // Inexact sum strictly between 1.0 and nextafter(1.0, kInf).
        TightSumComparisonTestCase{
            .terms = {1.0, std::numeric_limits<double>::denorm_min()},
            .rhs = 1.0,
            .expected_ordering = std::strong_ordering::greater},
        TightSumComparisonTestCase{
            .terms = {1.0, std::numeric_limits<double>::denorm_min()},
            .rhs = std::nextafter(1.0, kInf),
            .expected_ordering = std::strong_ordering::less},
        // Massive cancellation.
        TightSumComparisonTestCase{
            .terms = {1e100, 1e-100, -1e100},
            .rhs = 0.0,
            .expected_ordering = std::strong_ordering::greater},
        TightSumComparisonTestCase{
            .terms = {1e100, 1e-100, -1e100},
            .rhs = 1e-100,
            .expected_ordering = std::strong_ordering::equal},
        TightSumComparisonTestCase{
            .terms = {1e100, 1e-100, -1e100},
            .rhs = std::nextafter(1e-100, 0.0),
            .expected_ordering = std::strong_ordering::greater},
        TightSumComparisonTestCase{
            .terms = {1e100, 1e-100, -1e100},
            .rhs = std::nextafter(1e-100, kInf),
            .expected_ordering = std::strong_ordering::less},
        TightSumComparisonTestCase{
            .terms = {1e100, 1.0, -1.0, -1e100},
            .rhs = 0.0,
            .expected_ordering = std::strong_ordering::equal},
        // Finite sum exceeding double::max().
        TightSumComparisonTestCase{
            .terms = {std::numeric_limits<double>::max(), 1.0},
            .rhs = std::numeric_limits<double>::max(),
            .expected_ordering = std::strong_ordering::greater},
        TightSumComparisonTestCase{
            .terms = {std::numeric_limits<double>::max(), 1.0},
            .rhs = kInf,
            .expected_ordering = std::strong_ordering::less},
        // Infinite sum.
        TightSumComparisonTestCase{
            .terms = {1e100, kInf, -1e100},
            .rhs = kInf,
            .expected_ordering = std::strong_ordering::equal},
        TightSumComparisonTestCase{
            .terms = {1e100, kInf, -1e100},
            .rhs = std::numeric_limits<double>::max(),
            .expected_ordering = std::strong_ordering::greater}));

struct TightSumInt64ComparisonTestCase {
  std::vector<double> terms;
  int64_t rhs;
  std::strong_ordering expected_ordering;
};

using TightSumInt64ComparisonTest =
    testing::TestWithParam<TightSumInt64ComparisonTestCase>;

TEST_P(TightSumInt64ComparisonTest, LValueAndRValueComparisons) {
  const auto& param = GetParam();
  TightSum sum;
  for (const double x : param.terms) {
    sum.Add(x);
  }
  const std::strong_ordering reversed_ordering = 0 <=> param.expected_ordering;

  // L-value comparisons on both sides.
  EXPECT_EQ(sum <=> param.rhs, param.expected_ordering);
  EXPECT_EQ(param.rhs <=> sum, reversed_ordering);

  // R-value comparisons on both sides.
  EXPECT_EQ(TightSumOf<double>(param.terms) <=> param.rhs,
            param.expected_ordering);
  EXPECT_EQ(param.rhs <=> TightSumOf<double>(param.terms), reversed_ordering);

  // Synthesized relational operators.
  EXPECT_EQ(sum == param.rhs,
            param.expected_ordering == std::strong_ordering::equal);
  EXPECT_EQ(sum != param.rhs,
            param.expected_ordering != std::strong_ordering::equal);
  EXPECT_EQ(param.rhs == sum,
            param.expected_ordering == std::strong_ordering::equal);
  EXPECT_EQ(param.rhs != sum,
            param.expected_ordering != std::strong_ordering::equal);
  EXPECT_EQ(sum < param.rhs,
            param.expected_ordering == std::strong_ordering::less);
  EXPECT_EQ(sum <= param.rhs,
            param.expected_ordering != std::strong_ordering::greater);
  EXPECT_EQ(sum > param.rhs,
            param.expected_ordering == std::strong_ordering::greater);
  EXPECT_EQ(sum >= param.rhs,
            param.expected_ordering != std::strong_ordering::less);
  EXPECT_EQ(param.rhs < sum, reversed_ordering == std::strong_ordering::less);
  EXPECT_EQ(param.rhs <= sum,
            reversed_ordering != std::strong_ordering::greater);
  EXPECT_EQ(param.rhs > sum,
            reversed_ordering == std::strong_ordering::greater);
  EXPECT_EQ(param.rhs >= sum, reversed_ordering != std::strong_ordering::less);

  // Subsequent queries on the same TightSum must remain consistent after
  // CompareTo updates cached bounds.
  const auto [loose_lb, loose_ub] = sum.LooseBounds();
  const auto [tight_lb, tight_ub] = sum.TightBounds();
  EXPECT_LE(loose_lb, tight_lb);
  EXPECT_GE(loose_ub, tight_ub);
  if (param.expected_ordering == std::strong_ordering::equal) {
    EXPECT_EQ(std::make_pair(tight_lb, tight_ub), Int64DoubleBounds(param.rhs));
    if (param.rhs > std::numeric_limits<int64_t>::min()) {
      EXPECT_EQ(sum <=> param.rhs - 1, std::strong_ordering::greater);
    }
    if (param.rhs < std::numeric_limits<int64_t>::max()) {
      EXPECT_EQ(sum <=> param.rhs + 1, std::strong_ordering::less);
    }
  }
}

TEST_P(TightSumInt64ComparisonTest, NegatedComparisons) {
  const auto& param = GetParam();
  if (param.rhs == std::numeric_limits<int64_t>::min()) return;
  const std::vector<double> negated_terms = Negate(param.terms);
  const std::strong_ordering negated_ordering = 0 <=> param.expected_ordering;

  EXPECT_EQ(TightSumOf<double>(negated_terms) <=> -param.rhs, negated_ordering);
  EXPECT_EQ(-param.rhs <=> TightSumOf<double>(negated_terms),
            param.expected_ordering);
}

INSTANTIATE_TEST_SUITE_P(
    Values, TightSumInt64ComparisonTest,
    testing::Values(
        TightSumInt64ComparisonTestCase{
            .terms = {},
            .rhs = 0,
            .expected_ordering = std::strong_ordering::equal},
        TightSumInt64ComparisonTestCase{
            .terms = {},
            .rhs = 1,
            .expected_ordering = std::strong_ordering::less},
        TightSumInt64ComparisonTestCase{
            .terms = {1.0, 2.0},
            .rhs = 3,
            .expected_ordering = std::strong_ordering::equal},
        TightSumInt64ComparisonTestCase{
            .terms = {1.0, 2.0},
            .rhs = 2,
            .expected_ordering = std::strong_ordering::greater},
        TightSumInt64ComparisonTestCase{
            .terms = {1.0, 2.0},
            .rhs = 4,
            .expected_ordering = std::strong_ordering::less},
        // Non-integer and subnormal offsets around an integer.
        TightSumInt64ComparisonTestCase{
            .terms = {3.0, 0.25},
            .rhs = 3,
            .expected_ordering = std::strong_ordering::greater},
        TightSumInt64ComparisonTestCase{
            .terms = {3.0, 0.25},
            .rhs = 4,
            .expected_ordering = std::strong_ordering::less},
        TightSumInt64ComparisonTestCase{
            .terms = {1.0, std::numeric_limits<double>::denorm_min()},
            .rhs = 1,
            .expected_ordering = std::strong_ordering::greater},
        TightSumInt64ComparisonTestCase{
            .terms = {1.0, -std::numeric_limits<double>::denorm_min()},
            .rhs = 1,
            .expected_ordering = std::strong_ordering::less},
        TightSumInt64ComparisonTestCase{
            .terms = {1.0, -std::numeric_limits<double>::denorm_min()},
            .rhs = 0,
            .expected_ordering = std::strong_ordering::greater},
        // Massive cancellation.
        TightSumInt64ComparisonTestCase{
            .terms = {1e100, 1e-100, -1e100},
            .rhs = 0,
            .expected_ordering = std::strong_ordering::greater},
        TightSumInt64ComparisonTestCase{
            .terms = {1e100, 1e-100, -1e100},
            .rhs = 1,
            .expected_ordering = std::strong_ordering::less},
        TightSumInt64ComparisonTestCase{
            .terms = {1e100, 5.0, -2.0, -1e100},
            .rhs = 3,
            .expected_ordering = std::strong_ordering::equal},
        TightSumInt64ComparisonTestCase{
            .terms = {1e100, 10.0, -1e100},
            .rhs = (int64_t{1} << 60) + 127,
            .expected_ordering = std::strong_ordering::less},
        // Integers requiring > 53 bits of precision (not exact as double).
        TightSumInt64ComparisonTestCase{
            .terms = {std::ldexp(1.0, 53), 1.0},
            .rhs = int64_t{1} << 53,
            .expected_ordering = std::strong_ordering::greater},
        TightSumInt64ComparisonTestCase{
            .terms = {std::ldexp(1.0, 53), 1.0},
            .rhs = (int64_t{1} << 53) + 1,
            .expected_ordering = std::strong_ordering::equal},
        TightSumInt64ComparisonTestCase{
            .terms = {std::ldexp(1.0, 53), 1.0},
            .rhs = (int64_t{1} << 53) + 2,
            .expected_ordering = std::strong_ordering::less},
        TightSumInt64ComparisonTestCase{
            .terms = {1e100, std::ldexp(1.0, 60), 1.0, -1e100},
            .rhs = int64_t{1} << 60,
            .expected_ordering = std::strong_ordering::greater},
        TightSumInt64ComparisonTestCase{
            .terms = {1e100, std::ldexp(1.0, 60), 1.0, -1e100},
            .rhs = (int64_t{1} << 60) + 1,
            .expected_ordering = std::strong_ordering::equal},
        TightSumInt64ComparisonTestCase{
            .terms = {1e100, std::ldexp(1.0, 60), 1.0, -1e100},
            .rhs = (int64_t{1} << 60) + 2,
            .expected_ordering = std::strong_ordering::less},
        TightSumInt64ComparisonTestCase{
            .terms = {std::ldexp(1.0, 60), 0.5},
            .rhs = int64_t{1} << 60,
            .expected_ordering = std::strong_ordering::greater},
        TightSumInt64ComparisonTestCase{
            .terms = {std::ldexp(1.0, 60), 0.5},
            .rhs = (int64_t{1} << 60) + 1,
            .expected_ordering = std::strong_ordering::less},
        // Extreme int64_t values (2^63 - 1 and -2^63).
        TightSumInt64ComparisonTestCase{
            .terms = {std::ldexp(1.0, 63), -1.0},
            .rhs = std::numeric_limits<int64_t>::max(),
            .expected_ordering = std::strong_ordering::equal},
        TightSumInt64ComparisonTestCase{
            .terms = {std::ldexp(1.0, 63), -1.0},
            .rhs = std::numeric_limits<int64_t>::max() - 1,
            .expected_ordering = std::strong_ordering::greater},
        TightSumInt64ComparisonTestCase{
            .terms = {std::ldexp(1.0, 63)},
            .rhs = std::numeric_limits<int64_t>::max(),
            .expected_ordering = std::strong_ordering::greater},
        TightSumInt64ComparisonTestCase{
            .terms = {-std::ldexp(1.0, 63)},
            .rhs = std::numeric_limits<int64_t>::min(),
            .expected_ordering = std::strong_ordering::equal},
        TightSumInt64ComparisonTestCase{
            .terms = {-std::ldexp(1.0, 63)},
            .rhs = std::numeric_limits<int64_t>::min() + 1,
            .expected_ordering = std::strong_ordering::less},
        TightSumInt64ComparisonTestCase{
            .terms = {-std::ldexp(1.0, 63), 1.0},
            .rhs = std::numeric_limits<int64_t>::min(),
            .expected_ordering = std::strong_ordering::greater},
        TightSumInt64ComparisonTestCase{
            .terms = {-std::ldexp(1.0, 63), 1.0},
            .rhs = std::numeric_limits<int64_t>::min() + 1,
            .expected_ordering = std::strong_ordering::equal},
        TightSumInt64ComparisonTestCase{
            .terms = {-std::ldexp(1.0, 63), -1.0},
            .rhs = std::numeric_limits<int64_t>::min(),
            .expected_ordering = std::strong_ordering::less},
        // Finite and infinite sums outside int64_t range.
        TightSumInt64ComparisonTestCase{
            .terms = {1e100},
            .rhs = std::numeric_limits<int64_t>::max(),
            .expected_ordering = std::strong_ordering::greater},
        TightSumInt64ComparisonTestCase{
            .terms = {1e100, kInf, -1e100},
            .rhs = std::numeric_limits<int64_t>::max(),
            .expected_ordering = std::strong_ordering::greater},
        TightSumInt64ComparisonTestCase{
            .terms = {-1e100, -kInf, 1e100},
            .rhs = std::numeric_limits<int64_t>::min(),
            .expected_ordering = std::strong_ordering::less}));

struct TightSumTightBoundsTestCase {
  std::vector<double> terms;
  std::pair<double, double> expected_bounds;
};

using TightSumTightBoundsTest =
    testing::TestWithParam<TightSumTightBoundsTestCase>;

TEST_P(TightSumTightBoundsTest, BoundsAndSpecificationInvariants) {
  const auto& param = GetParam();
  TightSum sum;
  for (const double x : param.terms) {
    sum.Add(x);
  }

  // LooseBounds must be consistent with LooseLowerBound / LooseUpperBound and
  // enclose TightBounds.
  const auto [loose_lb, loose_ub] = sum.LooseBounds();
  EXPECT_EQ(sum.LooseLowerBound(), loose_lb);
  EXPECT_EQ(sum.LooseUpperBound(), loose_ub);
  EXPECT_LE(loose_lb, param.expected_bounds.first);
  EXPECT_GE(loose_ub, param.expected_bounds.second);

  // TightBounds must match TightLowerBound / TightUpperBound and
  // expected_bounds.
  EXPECT_EQ(sum.TightBounds(), param.expected_bounds);
  EXPECT_EQ(sum.TightLowerBound(), param.expected_bounds.first);
  EXPECT_EQ(sum.TightUpperBound(), param.expected_bounds.second);

  // Specification invariant: either exact (lb == ub) or adjacent doubles
  // strictly enclosing the sum.
  if (param.expected_bounds.first == param.expected_bounds.second) {
    EXPECT_EQ(sum <=> param.expected_bounds.first, std::strong_ordering::equal);
  } else {
    EXPECT_EQ(param.expected_bounds.second,
              std::nextafter(param.expected_bounds.first, kInf));
    EXPECT_EQ(sum <=> param.expected_bounds.first,
              std::strong_ordering::greater);
    EXPECT_EQ(sum <=> param.expected_bounds.second, std::strong_ordering::less);
  }
}

TEST_P(TightSumTightBoundsTest, NegatedBounds) {
  const auto& param = GetParam();
  TightSum sum = TightSumOf<double>(Negate(param.terms));
  const auto expected_neg_bounds = std::make_pair(
      param.expected_bounds.second == 0.0 ? 0.0 : -param.expected_bounds.second,
      param.expected_bounds.first == 0.0 ? 0.0 : -param.expected_bounds.first);

  EXPECT_EQ(sum.TightBounds(), expected_neg_bounds);
}

INSTANTIATE_TEST_SUITE_P(
    Values, TightSumTightBoundsTest,
    testing::Values(
        TightSumTightBoundsTestCase{.terms = {}, .expected_bounds = {0.0, 0.0}},
        TightSumTightBoundsTestCase{.terms = {0.0},
                                    .expected_bounds = {0.0, 0.0}},
        TightSumTightBoundsTestCase{.terms = {-0.0},
                                    .expected_bounds = {0.0, 0.0}},
        TightSumTightBoundsTestCase{.terms = {1.5, 2.25},
                                    .expected_bounds = {3.75, 3.75}},
        TightSumTightBoundsTestCase{.terms = {1e100, 3.5, -1e100},
                                    .expected_bounds = {3.5, 3.5}},
        TightSumTightBoundsTestCase{
            .terms = {std::numeric_limits<double>::max(),
                      std::numeric_limits<double>::denorm_min(),
                      -std::numeric_limits<double>::max()},
            .expected_bounds = {std::numeric_limits<double>::denorm_min(),
                                std::numeric_limits<double>::denorm_min()}},
        TightSumTightBoundsTestCase{
            .terms = {1.0, std::numeric_limits<double>::denorm_min()},
            .expected_bounds = {1.0, std::nextafter(1.0, kInf)}},
        TightSumTightBoundsTestCase{
            .terms = {1.0, -std::numeric_limits<double>::denorm_min()},
            .expected_bounds = {std::nextafter(1.0, 0.0), 1.0}},
        // Complete cancellation at largest exponent with non-zero dropped part
        // (exercises dichotomy in SlowTightBounds).
        TightSumTightBoundsTestCase{
            .terms = {std::ldexp(1.0, -500), std::ldexp(1.0, 500),
                      -std::ldexp(1.0, 500)},
            .expected_bounds = {std::ldexp(1.0, -500), std::ldexp(1.0, -500)}},
        TightSumTightBoundsTestCase{
            .terms = {std::ldexp(1.0, -500), std::ldexp(1.0, -600),
                      std::ldexp(1.0, 500), -std::ldexp(1.0, 500)},
            .expected_bounds = {std::ldexp(1.0, -500),
                                std::nextafter(std::ldexp(1.0, -500), kInf)}},
        // Finite overflow above double::max().
        TightSumTightBoundsTestCase{
            .terms = {std::numeric_limits<double>::max(), 1.0},
            .expected_bounds = {std::numeric_limits<double>::max(), kInf}},
        // Infinite sum.
        TightSumTightBoundsTestCase{.terms = {kInf, -1e100},
                                    .expected_bounds = {kInf, kInf}}));

TEST(TightSumTest, UnderflowSubnormalBounds) {
  const double kDenormMin = std::numeric_limits<double>::denorm_min();

  TightSum pos_underflow;
  pos_underflow.AddProd(kDenormMin, PowerOfTwo(-1));
  EXPECT_EQ(pos_underflow.TightBounds(), std::make_pair(0.0, kDenormMin));
  EXPECT_EQ(pos_underflow <=> 0.0, std::strong_ordering::greater);
  EXPECT_EQ(pos_underflow <=> kDenormMin, std::strong_ordering::less);
  EXPECT_EQ(pos_underflow <=> int64_t{0}, std::strong_ordering::greater);

  TightSum neg_underflow;
  neg_underflow.AddProd(-kDenormMin, PowerOfTwo(-1));
  EXPECT_EQ(neg_underflow.TightBounds(), std::make_pair(-kDenormMin, 0.0));
  EXPECT_EQ(neg_underflow <=> 0.0, std::strong_ordering::less);
  EXPECT_EQ(neg_underflow <=> -kDenormMin, std::strong_ordering::greater);
  EXPECT_EQ(neg_underflow <=> int64_t{0}, std::strong_ordering::less);
}

TEST(TightSumTest, Int64ExtremeValues) {
  const int64_t kMinInt = std::numeric_limits<int64_t>::min();
  const int64_t kMaxInt = std::numeric_limits<int64_t>::max();

  EXPECT_EQ(TightSum().Add(kMinInt).TightBounds(),
            std::make_pair(-std::ldexp(1.0, 63), -std::ldexp(1.0, 63)));
  EXPECT_EQ(TightSum().Add(kMinInt) <=> kMinInt, std::strong_ordering::equal);
  EXPECT_EQ(TightSum().Add(kMinInt) <=> kMinInt + 1,
            std::strong_ordering::less);
  EXPECT_EQ(TightSum().Add(kMaxInt).TightBounds(),
            std::make_pair(std::nextafter(std::ldexp(1.0, 63), 0.0),
                           std::ldexp(1.0, 63)));
  EXPECT_EQ(TightSum().Add(kMaxInt) <=> kMaxInt, std::strong_ordering::equal);
  EXPECT_EQ(TightSum().Add(kMaxInt) <=> kMaxInt - 1,
            std::strong_ordering::greater);
  EXPECT_EQ(TightSum().Add(kMaxInt).Add(kMinInt).TightBounds(),
            std::make_pair(-1.0, -1.0));
  EXPECT_EQ(TightSum().Add(kMaxInt).Add(kMinInt) <=> int64_t{-1},
            std::strong_ordering::equal);
}

TEST(TightSumTest, AccumulatorUint128Overflow) {
  // 8 * (2^63 - 1)^2 = 2^129 - 2^67 + 8, which overflows a 128-bit unsigned
  // accumulator at exponent 0 in ExponentOrderedSumBounds.
  const int64_t kMaxInt = std::numeric_limits<int64_t>::max();
  TightSum sum;
  for (int i = 0; i < 8; ++i) {
    sum.AddProd(kMaxInt, kMaxInt);
  }
  EXPECT_EQ(sum.TightBounds(),
            std::make_pair(std::nextafter(std::ldexp(1.0, 129), 0.0),
                           std::ldexp(1.0, 129)));

  sum.Add(-std::ldexp(1.0, 129)).Add(std::ldexp(1.0, 67));
  EXPECT_EQ(sum.TightBounds(), std::make_pair(8.0, 8.0));
  EXPECT_EQ(sum <=> int64_t{8}, std::strong_ordering::equal);
}

TEST(TightSumTest, IncrementalAdditionsAndQueries) {
  TightSum sum;
  sum.Add(1e100).Add(1.0);

  // First query sorts current terms and tightens bounds.
  EXPECT_EQ(sum <=> 1e100, std::strong_ordering::greater);
  EXPECT_EQ(sum.TightBounds(),
            std::make_pair(1e100, std::nextafter(1e100, kInf)));
  // Repeated TightBounds() returns cached result.
  EXPECT_EQ(sum.TightBounds(),
            std::make_pair(1e100, std::nextafter(1e100, kInf)));

  // Adding a new term invalidates tight_bounds_ and exercises inplace_merge on
  // the next query.
  sum.Add(-1e100);
  EXPECT_LE(sum.LooseLowerBound(), 1.0);
  EXPECT_GE(sum.LooseUpperBound(), 1.0);
  EXPECT_EQ(sum <=> 1.0, std::strong_ordering::equal);
  EXPECT_EQ(sum <=> int64_t{1}, std::strong_ordering::equal);
  EXPECT_EQ(sum.TightBounds(), std::make_pair(1.0, 1.0));
  EXPECT_EQ(sum.LooseBounds(), std::make_pair(1.0, 1.0));

  // Adding another term after exact tightening untightens bounds again.
  sum.Add(std::numeric_limits<double>::denorm_min());
  EXPECT_EQ(sum <=> 1.0, std::strong_ordering::greater);
  EXPECT_EQ(sum <=> int64_t{1}, std::strong_ordering::greater);
  EXPECT_EQ(sum.TightBounds(), std::make_pair(1.0, std::nextafter(1.0, kInf)));
}

TEST(TightSumTest, InfiniteProductsAndConsistentSigns) {
  TightSum pos_inf;
  pos_inf.Add(1e100)
      .AddProd(-kInf, -2.0, int64_t{3}, PowerOfTwo(2))
      .Add(-1e200)
      .Add(kInf);
  EXPECT_EQ(pos_inf.LooseBounds(), std::make_pair(kInf, kInf));
  EXPECT_EQ(pos_inf.TightBounds(), std::make_pair(kInf, kInf));
  EXPECT_EQ(pos_inf <=> kInf, std::strong_ordering::equal);
  EXPECT_EQ(pos_inf <=> std::numeric_limits<double>::max(),
            std::strong_ordering::greater);
  EXPECT_EQ(pos_inf <=> std::numeric_limits<int64_t>::max(),
            std::strong_ordering::greater);

  TightSum neg_inf;
  neg_inf.Add(1e100).AddProd(kInf, int64_t{-3}).Add(-kInf);
  EXPECT_EQ(neg_inf.LooseBounds(), std::make_pair(-kInf, -kInf));
  EXPECT_EQ(neg_inf.TightBounds(), std::make_pair(-kInf, -kInf));
  EXPECT_EQ(neg_inf <=> -kInf, std::strong_ordering::equal);
  EXPECT_EQ(neg_inf <=> -std::numeric_limits<double>::max(),
            std::strong_ordering::less);
  EXPECT_EQ(neg_inf <=> std::numeric_limits<int64_t>::min(),
            std::strong_ordering::less);
}

TEST(TightSumTest, TightSumOfAndTightDotProductHelpers) {
  EXPECT_EQ(TightSumOf<double>({}).TightBounds(), std::make_pair(0.0, 0.0));
  EXPECT_EQ(TightSumOf<double>({1e100, 2.5, -1e100}).TightBounds(),
            std::make_pair(2.5, 2.5));
  EXPECT_EQ(TightSumOf<int64_t>({(int64_t{1} << 60) + 1, -(int64_t{1} << 60)})
                .TightBounds(),
            std::make_pair(1.0, 1.0));

  EXPECT_EQ((TightDotProduct<double, double>({}, {}).TightBounds()),
            std::make_pair(0.0, 0.0));
  EXPECT_EQ(
      (TightDotProduct<double, double>({1e50, 1.5, -1e50}, {1e50, 2.0, 1e50})
           .TightBounds()),
      std::make_pair(3.0, 3.0));
  EXPECT_EQ((TightDotProduct<int64_t, int64_t>(
                 {(int64_t{1} << 50) + 1, -(int64_t{1} << 50)},
                 {int64_t{1} << 50, (int64_t{1} << 50) + 1})
                 .TightBounds()),
            std::make_pair(0.0, 0.0));
  EXPECT_EQ(
      (TightDotProduct<double, int64_t>({0.5, -0.25}, {int64_t{10}, int64_t{4}})
           .TightBounds()),
      std::make_pair(4.0, 4.0));
  EXPECT_EQ(
      (TightDotProduct<int64_t, double>({int64_t{10}, int64_t{4}}, {0.5, -0.25})
           .TightBounds()),
      std::make_pair(4.0, 4.0));
}

TEST(TightSumDeathTest, InvalidInputsCrash) {
  const double kNaN = std::numeric_limits<double>::quiet_NaN();
  EXPECT_DEATH(TightSum().Add(kNaN), "NaN not supported");
  EXPECT_DEATH(TightSum().AddProd(1.0, kNaN), "NaN not supported");
  EXPECT_DEATH(TightSum().AddProd(kInf, 0.0), "inf \\* 0 would give NaN");
  EXPECT_DEATH(TightSum().AddProd(int64_t{0}, -kInf),
               "inf \\* 0 would give NaN");
  EXPECT_DEATH(TightSum().Add(kInf).Add(-kInf),
               "Inconsistent infinite values in sum");
  EXPECT_DEATH(TightSum().Add(-kInf).AddProd(kInf, 2.0),
               "Inconsistent infinite values in sum");
  EXPECT_DEATH((TightDotProduct<double, double>({1.0}, {1.0, 2.0})), "");
}

struct TightSumFloorCeilTestCase {
  std::vector<double> terms;
  std::optional<int64_t> expected_floor;
  std::optional<int64_t> expected_ceil;
};

using TightSumFloorCeilTest = testing::TestWithParam<TightSumFloorCeilTestCase>;

TEST_P(TightSumFloorCeilTest, FloorAndCeilMatchExpected) {
  constexpr int64_t kMinInt = std::numeric_limits<int64_t>::min();
  constexpr int64_t kMaxInt = std::numeric_limits<int64_t>::max();
  const auto& param = GetParam();

  // Test on fresh TightSum instances (exercising both loose-bounds and
  // tight-bounds paths) as well as after TightBounds() is cached.
  EXPECT_EQ(TightSumOf<double>(param.terms).Int64Bounds(),
            std::make_pair(param.expected_floor, param.expected_ceil));
  EXPECT_EQ(TightSumOf<double>(param.terms).Int64Floor(), param.expected_floor);
  EXPECT_EQ(TightSumOf<double>(param.terms).Int64Ceil(), param.expected_ceil);

  TightSum sum = TightSumOf<double>(param.terms);
  sum.TightBounds();
  EXPECT_EQ(sum.Int64Bounds(),
            std::make_pair(param.expected_floor, param.expected_ceil));
  EXPECT_EQ(sum.Int64Floor(), param.expected_floor);
  EXPECT_EQ(sum.Int64Ceil(), param.expected_ceil);

  // Verify mathematical floor/ceil order invariants against CompareTo(int64_t).
  if (param.expected_floor.has_value()) {
    EXPECT_GE(sum, *param.expected_floor);
  }
  if (param.expected_floor.has_value() && *param.expected_floor < kMaxInt) {
    EXPECT_LT(sum, *param.expected_floor + 1);
  }
  if (param.expected_ceil.has_value()) {
    EXPECT_LE(sum, *param.expected_ceil);
  }
  if (param.expected_ceil.has_value() && *param.expected_ceil > kMinInt) {
    EXPECT_GT(sum, *param.expected_ceil - 1);
  }
}

INSTANTIATE_TEST_SUITE_P(
    Values, TightSumFloorCeilTest,
    testing::Values(
        TightSumFloorCeilTestCase{
            .terms = {}, .expected_floor = 0, .expected_ceil = 0},
        TightSumFloorCeilTestCase{
            .terms = {3.0}, .expected_floor = 3, .expected_ceil = 3},
        TightSumFloorCeilTestCase{
            .terms = {-3.0}, .expected_floor = -3, .expected_ceil = -3},
        TightSumFloorCeilTestCase{
            .terms = {3.25}, .expected_floor = 3, .expected_ceil = 4},
        TightSumFloorCeilTestCase{
            .terms = {-3.25}, .expected_floor = -4, .expected_ceil = -3},
        // Subnormal perturbations around integers.
        TightSumFloorCeilTestCase{
            .terms = {1.0, std::numeric_limits<double>::denorm_min()},
            .expected_floor = 1,
            .expected_ceil = 2},
        TightSumFloorCeilTestCase{
            .terms = {1.0, -std::numeric_limits<double>::denorm_min()},
            .expected_floor = 0,
            .expected_ceil = 1},
        TightSumFloorCeilTestCase{
            .terms = {-1.0, std::numeric_limits<double>::denorm_min()},
            .expected_floor = -1,
            .expected_ceil = 0},
        TightSumFloorCeilTestCase{
            .terms = {-1.0, -std::numeric_limits<double>::denorm_min()},
            .expected_floor = -2,
            .expected_ceil = -1},
        // Massive cancellation.
        TightSumFloorCeilTestCase{.terms = {1e100, 3.25, -1e100},
                                  .expected_floor = 3,
                                  .expected_ceil = 4},
        TightSumFloorCeilTestCase{.terms = {1e100, 1e-100, -1e100},
                                  .expected_floor = 0,
                                  .expected_ceil = 1},
        TightSumFloorCeilTestCase{.terms = {1e100, -1e-100, -1e100},
                                  .expected_floor = -1,
                                  .expected_ceil = 0},
        // High-precision values with >53 significant bits (requiring binary
        // search between adjacent doubles).
        TightSumFloorCeilTestCase{.terms = {std::ldexp(1.0, 53), 0.5},
                                  .expected_floor = int64_t{1} << 53,
                                  .expected_ceil = (int64_t{1} << 53) + 1},
        TightSumFloorCeilTestCase{.terms = {std::ldexp(1.0, 53), 1.0},
                                  .expected_floor = (int64_t{1} << 53) + 1,
                                  .expected_ceil = (int64_t{1} << 53) + 1},
        TightSumFloorCeilTestCase{.terms = {std::ldexp(1.0, 53), 1.5},
                                  .expected_floor = (int64_t{1} << 53) + 1,
                                  .expected_ceil = (int64_t{1} << 53) + 2},
        TightSumFloorCeilTestCase{
            .terms = {1e100, std::ldexp(1.0, 60), 123.25, -1e100},
            .expected_floor = (int64_t{1} << 60) + 123,
            .expected_ceil = (int64_t{1} << 60) + 124},
        TightSumFloorCeilTestCase{
            .terms = {-1e100, -std::ldexp(1.0, 60), -123.25, 1e100},
            .expected_floor = -(int64_t{1} << 60) - 124,
            .expected_ceil = -(int64_t{1} << 60) - 123},
        // Boundaries and saturation near INT64_MAX (2^63 - 1).
        TightSumFloorCeilTestCase{
            .terms = {std::ldexp(1.0, 63), -1.5},
            .expected_floor = std::numeric_limits<int64_t>::max() - 1,
            .expected_ceil = std::numeric_limits<int64_t>::max()},
        TightSumFloorCeilTestCase{
            .terms = {std::ldexp(1.0, 63), -1.0},
            .expected_floor = std::numeric_limits<int64_t>::max(),
            .expected_ceil = std::numeric_limits<int64_t>::max()},
        TightSumFloorCeilTestCase{
            .terms = {std::ldexp(1.0, 63), -0.5},
            .expected_floor = std::numeric_limits<int64_t>::max(),
            .expected_ceil = std::nullopt},
        TightSumFloorCeilTestCase{
            .terms = {std::ldexp(1.0, 63)},
            .expected_floor = std::numeric_limits<int64_t>::max(),
            .expected_ceil = std::nullopt},
        TightSumFloorCeilTestCase{
            .terms = {1e100},
            .expected_floor = std::numeric_limits<int64_t>::max(),
            .expected_ceil = std::nullopt},
        TightSumFloorCeilTestCase{
            .terms = {kInf, -1e100},
            .expected_floor = std::numeric_limits<int64_t>::max(),
            .expected_ceil = std::nullopt},
        // Boundaries and saturation near INT64_MIN (-2^63).
        TightSumFloorCeilTestCase{
            .terms = {-std::ldexp(1.0, 63), 1.0},
            .expected_floor = std::numeric_limits<int64_t>::min() + 1,
            .expected_ceil = std::numeric_limits<int64_t>::min() + 1},
        TightSumFloorCeilTestCase{
            .terms = {-std::ldexp(1.0, 63), 0.5},
            .expected_floor = std::numeric_limits<int64_t>::min(),
            .expected_ceil = std::numeric_limits<int64_t>::min() + 1},
        TightSumFloorCeilTestCase{
            .terms = {-std::ldexp(1.0, 63)},
            .expected_floor = std::numeric_limits<int64_t>::min(),
            .expected_ceil = std::numeric_limits<int64_t>::min()},
        TightSumFloorCeilTestCase{
            .terms = {-std::ldexp(1.0, 63), -0.5},
            .expected_floor = std::nullopt,
            .expected_ceil = std::numeric_limits<int64_t>::min()},
        TightSumFloorCeilTestCase{
            .terms = {-std::ldexp(1.0, 63), -1.0},
            .expected_floor = std::nullopt,
            .expected_ceil = std::numeric_limits<int64_t>::min()},
        TightSumFloorCeilTestCase{
            .terms = {-1e100},
            .expected_floor = std::nullopt,
            .expected_ceil = std::numeric_limits<int64_t>::min()},
        TightSumFloorCeilTestCase{
            .terms = {-kInf, 1e100},
            .expected_floor = std::nullopt,
            .expected_ceil = std::numeric_limits<int64_t>::min()}));

TEST(TightSumTest, SaturatedFloorAndCeilUnderflowSubnormals) {
  const double kDenormMin = std::numeric_limits<double>::denorm_min();

  TightSum pos_underflow;
  pos_underflow.AddProd(kDenormMin, PowerOfTwo(-1));
  EXPECT_EQ(pos_underflow.Int64Floor(), 0);
  EXPECT_EQ(pos_underflow.Int64Ceil(), 1);

  TightSum neg_underflow;
  neg_underflow.AddProd(-kDenormMin, PowerOfTwo(-1));
  EXPECT_EQ(neg_underflow.Int64Floor(), -1);
  EXPECT_EQ(neg_underflow.Int64Ceil(), 0);
}

TEST(TightSumTest, InfiniteWorks) {
  const double kInf = std::numeric_limits<double>::infinity();

  EXPECT_EQ(TightSum().Add(kInf).TightBounds(), std::make_pair(kInf, kInf));
  EXPECT_EQ(TightSum().Add(-kInf).TightBounds(), std::make_pair(-kInf, -kInf));
}

TEST(TightSumTest, AddAndAddProdWithTightSum) {
  // High-precision cancellation across two TightSums.
  TightSum a;
  a.Add(1e100).AddProd(0.5, int64_t{2085585672099744623LL});
  TightSum b;
  b.Add(1e100).AddProd(0.5, int64_t{2085585672099744620LL});

  TightSum diff;
  diff.Add(a).AddProd(b, /*negate=*/true);
  EXPECT_EQ(diff.TightBounds(), std::make_pair(1.5, 1.5));

  // Negative TightSum with negate=false, negate=true, and PowerOfTwo scaling.
  TightSum neg_sum;
  neg_sum.Add(-1e100).Add(3.25).Add(1e100).Add(-10.0);  // -6.75
  EXPECT_EQ(TightSum().Add(neg_sum).TightBounds(),
            std::make_pair(-6.75, -6.75));
  EXPECT_EQ(TightSum().AddProd(neg_sum, /*negate=*/true).TightBounds(),
            std::make_pair(6.75, 6.75));
  EXPECT_EQ(TightSum()
                .AddProd(neg_sum, /*negate=*/false, PowerOfTwo(2))
                .TightBounds(),
            std::make_pair(-27.0, -27.0));
  EXPECT_EQ(TightSum()
                .AddProd(neg_sum, /*negate=*/true, PowerOfTwo(-1))
                .TightBounds(),
            std::make_pair(3.375, 3.375));

  // Negative power-of-two TightSum after TightBounds() pops all digits.
  TightSum neg_pow2;
  neg_pow2.Add(-4.0).Add(-std::ldexp(1.0, -256)).Add(std::ldexp(1.0, -256));
  EXPECT_EQ(neg_pow2.TightBounds(), std::make_pair(-4.0, -4.0));
  EXPECT_EQ(TightSum().Add(neg_pow2).TightBounds(), std::make_pair(-4.0, -4.0));
  EXPECT_EQ(TightSum().AddProd(neg_pow2, /*negate=*/true).TightBounds(),
            std::make_pair(4.0, 4.0));
  EXPECT_EQ(TightSum().Add(5.0).Add(neg_pow2).TightBounds(),
            std::make_pair(1.0, 1.0));
  EXPECT_EQ(
      TightSum().Add(5.0).AddProd(neg_pow2, /*negate=*/true).TightBounds(),
      std::make_pair(9.0, 9.0));

  // Self-addition and self-subtraction.
  TightSum self_sum;
  self_sum.Add(2.5);
  EXPECT_EQ(self_sum.TightBounds(), std::make_pair(2.5, 2.5));
  self_sum.Add(self_sum);
  EXPECT_EQ(self_sum.TightBounds(), std::make_pair(5.0, 5.0));
  self_sum.AddProd(self_sum, /*negate=*/true);
  EXPECT_EQ(self_sum.TightBounds(), std::make_pair(0.0, 0.0));

  // Infinite TightSums.
  TightSum inf_sum;
  inf_sum.Add(kInf);
  EXPECT_EQ(TightSum().Add(1.0).Add(inf_sum).TightBounds(),
            std::make_pair(kInf, kInf));
  EXPECT_EQ(TightSum().Add(1.0).AddProd(inf_sum, /*negate=*/true).TightBounds(),
            std::make_pair(-kInf, -kInf));
}

TEST(TightSumTest, Negate) {
  EXPECT_EQ(TightSum().Negate().TightBounds(), std::make_pair(0.0, 0.0));
  EXPECT_EQ(TightSum().Add(1.0).Add(-1.0).Negate().TightBounds(),
            std::make_pair(0.0, 0.0));
  EXPECT_EQ(TightSum().Add(3.25).Negate().TightBounds(),
            std::make_pair(-3.25, -3.25));
  EXPECT_EQ(TightSum().Add(-3.25).Negate().TightBounds(),
            std::make_pair(3.25, 3.25));
  EXPECT_EQ(TightSum().Add(kInf).Negate().TightBounds(),
            std::make_pair(-kInf, -kInf));
  EXPECT_EQ(TightSum().Add(-kInf).Negate().TightBounds(),
            std::make_pair(kInf, kInf));
}

TEST(FastILogBTest, SpecialValues) {
  EXPECT_EQ(FastILogB(0.0), std::numeric_limits<int>::min());
  EXPECT_EQ(FastILogB(-0.0), std::numeric_limits<int>::min());
  EXPECT_EQ(FastILogB(kInf), std::numeric_limits<int>::max());
  EXPECT_EQ(FastILogB(-kInf), std::numeric_limits<int>::max());
}

TEST(FastILogBTest, NormalAndSubnormalValues) {
  constexpr double kDenormMin = std::numeric_limits<double>::denorm_min();
  constexpr double kMinNormal = std::numeric_limits<double>::min();
  constexpr double kMaxNormal = std::numeric_limits<double>::max();

  // Subnormal boundaries: [2^-1074, 2^-1022).
  EXPECT_EQ(FastILogB(kDenormMin), -1074);
  EXPECT_EQ(FastILogB(-kDenormMin), -1074);
  EXPECT_EQ(FastILogB(2.0 * kDenormMin), -1073);
  EXPECT_EQ(FastILogB(-2.0 * kDenormMin), -1073);
  EXPECT_EQ(FastILogB(3.0 * kDenormMin), -1073);
  EXPECT_EQ(FastILogB(-3.0 * kDenormMin), -1073);
  const double kMaxSubnormal = std::nextafter(kMinNormal, 0.0);
  EXPECT_EQ(FastILogB(kMaxSubnormal), -1023);
  EXPECT_EQ(FastILogB(-kMaxSubnormal), -1023);

  // Normal boundaries: [2^-1022, 2^1024).
  EXPECT_EQ(FastILogB(kMinNormal), -1022);
  EXPECT_EQ(FastILogB(-kMinNormal), -1022);
  EXPECT_EQ(FastILogB(0.5), -1);
  EXPECT_EQ(FastILogB(-0.5), -1);
  EXPECT_EQ(FastILogB(std::nextafter(1.0, 0.0)), -1);
  EXPECT_EQ(FastILogB(-std::nextafter(1.0, 0.0)), -1);
  EXPECT_EQ(FastILogB(1.0), 0);
  EXPECT_EQ(FastILogB(-1.0), 0);
  EXPECT_EQ(FastILogB(1.5), 0);
  EXPECT_EQ(FastILogB(-1.5), 0);
  EXPECT_EQ(FastILogB(std::nextafter(2.0, 1.0)), 0);
  EXPECT_EQ(FastILogB(-std::nextafter(2.0, 1.0)), 0);
  EXPECT_EQ(FastILogB(2.0), 1);
  EXPECT_EQ(FastILogB(-2.0), 1);
  EXPECT_EQ(FastILogB(kMaxNormal), 1023);
  EXPECT_EQ(FastILogB(-kMaxNormal), 1023);
}

TEST(FastOneExpTest, NormalSubnormalAndOutOfRangeExponents) {
  constexpr double kDenormMin = std::numeric_limits<double>::denorm_min();
  constexpr double kMinNormal = std::numeric_limits<double>::min();

  // Underflow (< -1074).
  EXPECT_EQ(FastTwoExp(std::numeric_limits<int>::min()), 0.0);
  EXPECT_EQ(FastTwoExp(-10000), 0.0);
  EXPECT_EQ(FastTwoExp(-1075), 0.0);

  // Subnormal powers of two [-1074, -1023].
  EXPECT_EQ(FastTwoExp(-1074), kDenormMin);
  EXPECT_EQ(FastTwoExp(-1073), 2.0 * kDenormMin);
  EXPECT_EQ(FastTwoExp(-1050), std::ldexp(1.0, -1050));
  EXPECT_EQ(FastTwoExp(-1023), std::ldexp(1.0, -1023));

  // Normal powers of two [-1022, 1023].
  EXPECT_EQ(FastTwoExp(-1022), kMinNormal);
  EXPECT_EQ(FastTwoExp(-1), 0.5);
  EXPECT_EQ(FastTwoExp(0), 1.0);
  EXPECT_EQ(FastTwoExp(1), 2.0);
  EXPECT_EQ(FastTwoExp(52), std::ldexp(1.0, 52));
  EXPECT_EQ(FastTwoExp(1023), std::ldexp(1.0, 1023));

  // Overflow (> 1023).
  EXPECT_EQ(FastTwoExp(1024), kInf);
  EXPECT_EQ(FastTwoExp(10000), kInf);
  EXPECT_EQ(FastTwoExp(std::numeric_limits<int>::max()), kInf);
}

TEST(FastLdExpTest, ZeroAndInfinities) {
  for (const int exp : {std::numeric_limits<int>::min(), -2000, -1, 0, 1, 2000,
                        std::numeric_limits<int>::max()}) {
    EXPECT_EQ(FastLdExp(0.0, exp), 0.0);
    EXPECT_FALSE(std::signbit(FastLdExp(0.0, exp)));
    EXPECT_EQ(FastLdExp(-0.0, exp), 0.0);
    EXPECT_FALSE(std::signbit(FastLdExp(-0.0, exp)));
    EXPECT_EQ(FastLdExp(kInf, exp), kInf);
    EXPECT_EQ(FastLdExp(-kInf, exp), -kInf);
  }
}

TEST(FastLdExpTest, NormalInputsToNormalSubnormalUnderflowAndOverflow) {
  constexpr double kDenormMin = std::numeric_limits<double>::denorm_min();
  constexpr double kMinNormal = std::numeric_limits<double>::min();
  constexpr double kMaxNormal = std::numeric_limits<double>::max();

  // Normal to normal.
  EXPECT_EQ(FastLdExp(1.5, 0), 1.5);
  EXPECT_EQ(FastLdExp(-1.5, 0), -1.5);
  EXPECT_EQ(FastLdExp(1.5, 3), 12.0);
  EXPECT_EQ(FastLdExp(-1.5, -2), -0.375);
  EXPECT_EQ(FastLdExp(kMinNormal, 2045), std::ldexp(1.0, 1023));
  EXPECT_EQ(FastLdExp(std::ldexp(1.0, 1023), -2045), kMinNormal);

  // Normal to overflow.
  EXPECT_EQ(FastLdExp(1.0, 1024), kInf);
  EXPECT_EQ(FastLdExp(-1.0, 1024), -kInf);
  EXPECT_EQ(FastLdExp(kMinNormal, 2046), kInf);
  EXPECT_EQ(FastLdExp(-kMinNormal, 2046), -kInf);
  EXPECT_EQ(FastLdExp(1.5, std::numeric_limits<int>::max()), kInf);
  EXPECT_EQ(FastLdExp(-1.5, std::numeric_limits<int>::max()), -kInf);

  // Normal to subnormal (exact and truncated toward zero).
  EXPECT_EQ(FastLdExp(1.0, -1023), std::ldexp(1.0, -1023));
  EXPECT_EQ(FastLdExp(-1.0, -1023), -std::ldexp(1.0, -1023));
  EXPECT_EQ(FastLdExp(1.0, -1074), kDenormMin);
  EXPECT_EQ(FastLdExp(-1.0, -1074), -kDenormMin);
  EXPECT_EQ(FastLdExp(1.75, -1074), kDenormMin);
  EXPECT_EQ(FastLdExp(-1.75, -1074), -kDenormMin);
  EXPECT_EQ(FastLdExp(1.75, -1073), 3.0 * kDenormMin);
  EXPECT_EQ(FastLdExp(-1.75, -1073), -3.0 * kDenormMin);
  EXPECT_EQ(FastLdExp(kMaxNormal, -2097), kDenormMin);
  EXPECT_EQ(FastLdExp(-kMaxNormal, -2097), -kDenormMin);

  // Normal to underflow (returns +0.0).
  EXPECT_EQ(FastLdExp(1.0, -1075), 0.0);
  EXPECT_FALSE(std::signbit(FastLdExp(-1.0, -1075)));
  EXPECT_EQ(FastLdExp(kMaxNormal, -2098), 0.0);
  EXPECT_FALSE(std::signbit(FastLdExp(-kMaxNormal, -2098)));
  EXPECT_EQ(FastLdExp(1.0, std::numeric_limits<int>::min()), 0.0);
  EXPECT_FALSE(std::signbit(FastLdExp(-1.0, std::numeric_limits<int>::min())));
}

TEST(FastLdExpTest, SubnormalInputsToZeroSubnormalNormalAndOverflow) {
  constexpr double kDenormMin = std::numeric_limits<double>::denorm_min();
  constexpr double kMinNormal = std::numeric_limits<double>::min();

  // Subnormal with negative exponent (truncating to smaller subnormal or +0.0).
  EXPECT_EQ(FastLdExp(3.0 * kDenormMin, -1), kDenormMin);
  EXPECT_EQ(FastLdExp(-3.0 * kDenormMin, -1), -kDenormMin);
  EXPECT_EQ(FastLdExp(kDenormMin, -1), 0.0);
  EXPECT_EQ(FastLdExp(-kDenormMin, -1), 0.0);
  EXPECT_FALSE(std::signbit(FastLdExp(-kDenormMin, -1)));
  EXPECT_EQ(FastLdExp(kDenormMin, -52), 0.0);
  EXPECT_FALSE(std::signbit(FastLdExp(-kDenormMin, -52)));
  EXPECT_EQ(FastLdExp(kDenormMin, std::numeric_limits<int>::min()), 0.0);

  // Subnormal remaining subnormal (0 <= exponent < s).
  EXPECT_EQ(FastLdExp(kDenormMin, 0), kDenormMin);
  EXPECT_EQ(FastLdExp(-kDenormMin, 0), -kDenormMin);
  EXPECT_EQ(FastLdExp(kDenormMin, 10), std::ldexp(kDenormMin, 10));
  EXPECT_EQ(FastLdExp(-3.0 * kDenormMin, 50),
            std::ldexp(-3.0 * kDenormMin, 50));

  // Subnormal promoted to normal (exponent >= s).
  EXPECT_EQ(FastLdExp(kDenormMin, 52), kMinNormal);
  EXPECT_EQ(FastLdExp(-kDenormMin, 52), -kMinNormal);
  EXPECT_EQ(FastLdExp(3.0 * kDenormMin, 51), 1.5 * kMinNormal);
  EXPECT_EQ(FastLdExp(-3.0 * kDenormMin, 51), -1.5 * kMinNormal);
  EXPECT_EQ(FastLdExp(kDenormMin, 2097), std::ldexp(1.0, 1023));
  EXPECT_EQ(FastLdExp(-kDenormMin, 2097), -std::ldexp(1.0, 1023));

  // Subnormal promoted to overflow.
  EXPECT_EQ(FastLdExp(kDenormMin, 2098), kInf);
  EXPECT_EQ(FastLdExp(-kDenormMin, 2098), -kInf);
  EXPECT_EQ(FastLdExp(kDenormMin, std::numeric_limits<int>::max()), kInf);
  EXPECT_EQ(FastLdExp(-kDenormMin, std::numeric_limits<int>::max()), -kInf);
}

void ExpectAllFivePrecisionFunctions(const double v, const int p,
                                     const double expected_round,
                                     const double expected_trunc,
                                     const double expected_away) {
  const double expected_floor = v < 0.0 ? expected_away : expected_trunc;
  const double expected_ceil = v > 0.0 ? expected_away : expected_trunc;

  const double r_round = RoundToPrecision(v, p);
  const double r_trunc = TruncToPrecision(v, p);
  const double r_away = RoundAwayFromZeroToPrecision(v, p);
  const double r_floor = FloorToPrecision(v, p);
  const double r_ceil = CeilToPrecision(v, p);

  EXPECT_EQ(r_round, expected_round) << "v=" << v << " p=" << p;
  EXPECT_EQ(r_trunc, expected_trunc) << "v=" << v << " p=" << p;
  EXPECT_EQ(r_away, expected_away) << "v=" << v << " p=" << p;
  EXPECT_EQ(r_floor, expected_floor) << "v=" << v << " p=" << p;
  EXPECT_EQ(r_ceil, expected_ceil) << "v=" << v << " p=" << p;

  if (r_round == 0.0) EXPECT_FALSE(std::signbit(r_round));
  if (r_trunc == 0.0) EXPECT_FALSE(std::signbit(r_trunc));
  if (r_away == 0.0) EXPECT_FALSE(std::signbit(r_away));
  if (r_floor == 0.0) EXPECT_FALSE(std::signbit(r_floor));
  if (r_ceil == 0.0) EXPECT_FALSE(std::signbit(r_ceil));
}

TEST(ToPrecisionTest, ZeroAndInfinities) {
  for (const int p :
       {std::numeric_limits<int>::min(), -2000, -1074, -1022, -1, 0, 1, 1023,
        1024, 2000, std::numeric_limits<int>::max()}) {
    ExpectAllFivePrecisionFunctions(0.0, p, 0.0, 0.0, 0.0);
    ExpectAllFivePrecisionFunctions(-0.0, p, 0.0, 0.0, 0.0);
    ExpectAllFivePrecisionFunctions(kInf, p, kInf, kInf, kInf);
    ExpectAllFivePrecisionFunctions(-kInf, p, -kInf, -kInf, -kInf);
  }
}

TEST(ToPrecisionTest, NormalValuesAndTieBreaking) {
  // Exact multiples remain unchanged across all 5 functions.
  for (const int p : {std::numeric_limits<int>::min(), -1074, -52, -1}) {
    ExpectAllFivePrecisionFunctions(1.5, p, 1.5, 1.5, 1.5);
    ExpectAllFivePrecisionFunctions(-1.5, p, -1.5, -1.5, -1.5);
  }
  ExpectAllFivePrecisionFunctions(1.0, 0, 1.0, 1.0, 1.0);
  ExpectAllFivePrecisionFunctions(-1.0, 0, -1.0, -1.0, -1.0);

  // Ties at 0.5 * 2^p when exp + 1 == p (e.g. v = +/-0.5, p = 0) and when
  // exp == p (e.g. v = +/-1.5, p = 0; v = +/-1.25, p = -1).
  ExpectAllFivePrecisionFunctions(0.5, 0, 1.0, 0.0, 1.0);
  ExpectAllFivePrecisionFunctions(-0.5, 0, -1.0, 0.0, -1.0);
  ExpectAllFivePrecisionFunctions(1.5, 0, 2.0, 1.0, 2.0);
  ExpectAllFivePrecisionFunctions(-1.5, 0, -2.0, -1.0, -2.0);
  ExpectAllFivePrecisionFunctions(1.25, -1, 1.5, 1.0, 1.5);
  ExpectAllFivePrecisionFunctions(-1.25, -1, -1.5, -1.0, -1.5);

  // Non-ties below and above the midpoint.
  ExpectAllFivePrecisionFunctions(1.25, 0, 1.0, 1.0, 2.0);
  ExpectAllFivePrecisionFunctions(-1.25, 0, -1.0, -1.0, -2.0);
  ExpectAllFivePrecisionFunctions(1.75, 0, 2.0, 1.0, 2.0);
  ExpectAllFivePrecisionFunctions(-1.75, 0, -2.0, -1.0, -2.0);
  ExpectAllFivePrecisionFunctions(std::nextafter(0.5, 0.0), 0, 0.0, 0.0, 1.0);
  ExpectAllFivePrecisionFunctions(-std::nextafter(0.5, 0.0), 0, 0.0, 0.0, -1.0);
  ExpectAllFivePrecisionFunctions(0.75, 0, 1.0, 0.0, 1.0);
  ExpectAllFivePrecisionFunctions(-0.75, 0, -1.0, 0.0, -1.0);

  // Bit positions across 32-bit boundary (first_lost_position in [0, 51]).
  for (int k = 0; k <= 52; ++k) {
    const double base = 1.0;
    const double delta = std::ldexp(1.0, -k);
    const double v = base + (k > 0 ? delta : 0.0);
    // At precision_exponent = -k + 1, delta = 0.5 * 2^p (exact tie).
    if (k >= 1) {
      const double step = std::ldexp(1.0, -k + 1);
      ExpectAllFivePrecisionFunctions(v, -k + 1, base + step, base,
                                      base + step);
      ExpectAllFivePrecisionFunctions(-v, -k + 1, -(base + step), -base,
                                      -(base + step));
    }
    // At precision_exponent = -k, v is an exact multiple.
    ExpectAllFivePrecisionFunctions(v, -k, v, v, v);
    ExpectAllFivePrecisionFunctions(-v, -k, -v, -v, -v);
  }
}

TEST(ToPrecisionTest, CarryIntoExponentAndOverflowToInfinity) {
  constexpr double kMaxNormal = std::numeric_limits<double>::max();

  // Carry across a normal power-of-two boundary: 2.0 - ulp rounded to 2^-51.
  const double below_two = std::nextafter(2.0, 1.0);
  ExpectAllFivePrecisionFunctions(below_two, -51, 2.0,
                                  std::nextafter(below_two, 1.0), 2.0);
  ExpectAllFivePrecisionFunctions(-below_two, -51, -2.0,
                                  -std::nextafter(below_two, 1.0), -2.0);

  // Carry out of maximum finite double (exp = 1023) into +/-infinity.
  ExpectAllFivePrecisionFunctions(kMaxNormal, 971, kMaxNormal, kMaxNormal,
                                  kMaxNormal);
  ExpectAllFivePrecisionFunctions(-kMaxNormal, 971, -kMaxNormal, -kMaxNormal,
                                  -kMaxNormal);
  const double max_trunc_972 = std::nextafter(kMaxNormal, 0.0);
  ExpectAllFivePrecisionFunctions(kMaxNormal, 972, kInf, max_trunc_972, kInf);
  ExpectAllFivePrecisionFunctions(-kMaxNormal, 972, -kInf, -max_trunc_972,
                                  -kInf);
  ExpectAllFivePrecisionFunctions(kMaxNormal, 1023, kInf, std::ldexp(1.0, 1023),
                                  kInf);
  ExpectAllFivePrecisionFunctions(-kMaxNormal, 1023, -kInf,
                                  -std::ldexp(1.0, 1023), -kInf);
  ExpectAllFivePrecisionFunctions(kMaxNormal, 1024, kInf, 0.0, kInf);
  ExpectAllFivePrecisionFunctions(-kMaxNormal, 1024, -kInf, 0.0, -kInf);
  ExpectAllFivePrecisionFunctions(kMaxNormal, 1025, 0.0, 0.0, kInf);
  ExpectAllFivePrecisionFunctions(-kMaxNormal, 1025, 0.0, 0.0, -kInf);
  ExpectAllFivePrecisionFunctions(1.0, std::numeric_limits<int>::max(), 0.0,
                                  0.0, kInf);
  ExpectAllFivePrecisionFunctions(-1.0, std::numeric_limits<int>::max(), 0.0,
                                  0.0, -kInf);
}

TEST(ToPrecisionTest, SubnormalValuesAndPromotionToNormal) {
  constexpr double kDenormMin = std::numeric_limits<double>::denorm_min();
  constexpr double kMinNormal = std::numeric_limits<double>::min();
  const double kMaxSubnormal = std::nextafter(kMinNormal, 0.0);

  // Smallest subnormal (2^-1074).
  ExpectAllFivePrecisionFunctions(kDenormMin, std::numeric_limits<int>::min(),
                                  kDenormMin, kDenormMin, kDenormMin);
  ExpectAllFivePrecisionFunctions(-kDenormMin, std::numeric_limits<int>::min(),
                                  -kDenormMin, -kDenormMin, -kDenormMin);
  ExpectAllFivePrecisionFunctions(kDenormMin, -1074, kDenormMin, kDenormMin,
                                  kDenormMin);
  ExpectAllFivePrecisionFunctions(-kDenormMin, -1074, -kDenormMin, -kDenormMin,
                                  -kDenormMin);
  // At p = -1073, kDenormMin == 0.5 * 2^-1073 (exact tie).
  ExpectAllFivePrecisionFunctions(kDenormMin, -1073, 2.0 * kDenormMin, 0.0,
                                  2.0 * kDenormMin);
  ExpectAllFivePrecisionFunctions(-kDenormMin, -1073, -2.0 * kDenormMin, 0.0,
                                  -2.0 * kDenormMin);
  ExpectAllFivePrecisionFunctions(kDenormMin, -1072, 0.0, 0.0,
                                  4.0 * kDenormMin);
  ExpectAllFivePrecisionFunctions(-kDenormMin, -1072, 0.0, 0.0,
                                  -4.0 * kDenormMin);
  ExpectAllFivePrecisionFunctions(kDenormMin, -1022, 0.0, 0.0, kMinNormal);
  ExpectAllFivePrecisionFunctions(-kDenormMin, -1022, 0.0, 0.0, -kMinNormal);
  ExpectAllFivePrecisionFunctions(kDenormMin, -1021, 0.0, 0.0,
                                  2.0 * kMinNormal);
  ExpectAllFivePrecisionFunctions(-kDenormMin, -1021, 0.0, 0.0,
                                  -2.0 * kMinNormal);

  // 2^-1023 == 0.5 * kMinNormal (largest power-of-two subnormal).
  const double half_min_normal = std::ldexp(1.0, -1023);
  ExpectAllFivePrecisionFunctions(half_min_normal, -1023, half_min_normal,
                                  half_min_normal, half_min_normal);
  ExpectAllFivePrecisionFunctions(-half_min_normal, -1023, -half_min_normal,
                                  -half_min_normal, -half_min_normal);
  ExpectAllFivePrecisionFunctions(half_min_normal, -1022, kMinNormal, 0.0,
                                  kMinNormal);
  ExpectAllFivePrecisionFunctions(-half_min_normal, -1022, -kMinNormal, 0.0,
                                  -kMinNormal);
  ExpectAllFivePrecisionFunctions(half_min_normal, -1021, 0.0, 0.0,
                                  2.0 * kMinNormal);
  ExpectAllFivePrecisionFunctions(-half_min_normal, -1021, 0.0, 0.0,
                                  -2.0 * kMinNormal);

  // Largest subnormal (kMinNormal - kDenormMin) promoting into normal
  // kMinNormal.
  ExpectAllFivePrecisionFunctions(kMaxSubnormal, -1073, kMinNormal,
                                  kMaxSubnormal - kDenormMin, kMinNormal);
  ExpectAllFivePrecisionFunctions(-kMaxSubnormal, -1073, -kMinNormal,
                                  -(kMaxSubnormal - kDenormMin), -kMinNormal);
  ExpectAllFivePrecisionFunctions(kMaxSubnormal, -1022, kMinNormal, 0.0,
                                  kMinNormal);
  ExpectAllFivePrecisionFunctions(-kMaxSubnormal, -1022, -kMinNormal, 0.0,
                                  -kMinNormal);
}

TEST(IsPowerOfTwoTest, NormalSubnormalAndEdgeCases) {
  EXPECT_FALSE(IsPowerOfTwo(0.0));
  EXPECT_FALSE(IsPowerOfTwo(-0.0));
  EXPECT_FALSE(IsPowerOfTwo(-1.0));
  EXPECT_FALSE(IsPowerOfTwo(-2.0));
  EXPECT_FALSE(IsPowerOfTwo(kInf));
  EXPECT_FALSE(IsPowerOfTwo(-kInf));
  EXPECT_FALSE(IsPowerOfTwo(std::numeric_limits<double>::quiet_NaN()));
  EXPECT_FALSE(IsPowerOfTwo(std::numeric_limits<double>::max()));
  EXPECT_FALSE(IsPowerOfTwo(3.0 * std::numeric_limits<double>::denorm_min()));

  for (int exp = -1074; exp <= 1023; ++exp) {
    const double p = FastTwoExp(exp);
    EXPECT_TRUE(IsPowerOfTwo(p)) << exp;
    EXPECT_FALSE(IsPowerOfTwo(-p)) << exp;
    // At `exp == -1073`, `FastStepDown(2^-1073) == 2^-1074` is still a power of
    // two; for all larger exponents, `FastStepDown(2^exp)` has all 1-bits.
    if (exp > -1073) EXPECT_FALSE(IsPowerOfTwo(FastStepDown(p))) << exp;
    if (exp < 1023 && exp > -1074) {
      EXPECT_FALSE(IsPowerOfTwo(FastStepUp(p))) << exp;
    }
  }
}

TEST(OddSignificandTest, NormalAndSubnormalValues) {
  for (int exp = -1074; exp <= 1023; ++exp) {
    EXPECT_EQ(OddSignificand(FastTwoExp(exp)), 1) << exp;
  }
  EXPECT_EQ(OddSignificand(3.0), 3);
  EXPECT_EQ(OddSignificand(12.0), 3);
  EXPECT_EQ(OddSignificand(0.375), 3);
  EXPECT_EQ(OddSignificand(3.0 * std::numeric_limits<double>::denorm_min()), 3);
  EXPECT_EQ(OddSignificand(std::ldexp(15625.0, -6)), 15625);
  EXPECT_EQ(OddSignificand(std::numeric_limits<double>::max()),
            (uint64_t{1} << 53) - 1);
}

// Verify constexpr evaluation of TwoAdicValuation() on normal and subnormal
// values.
static_assert(TwoAdicValuation(1.0) == 0);
static_assert(TwoAdicValuation(-1.5) == -1);
static_assert(TwoAdicValuation(12.0) == 2);
static_assert(TwoAdicValuation(std::numeric_limits<double>::denorm_min()) ==
              -1074);
static_assert(TwoAdicValuation(std::numeric_limits<double>::min()) == -1022);
static_assert(TwoAdicValuation(std::numeric_limits<double>::max()) == 971);

struct TwoAdicValuationTestCase {
  double v;
  int expected_valuation;
};

using TwoAdicValuationTest = testing::TestWithParam<TwoAdicValuationTestCase>;

TEST_P(TwoAdicValuationTest, Pos) {
  const auto param = GetParam();
  EXPECT_EQ(TwoAdicValuation(param.v), param.expected_valuation);
}

TEST_P(TwoAdicValuationTest, Neg) {
  const auto param = GetParam();
  EXPECT_EQ(TwoAdicValuation(-param.v), param.expected_valuation);
}

TEST_P(TwoAdicValuationTest, MatchesOddSignificand) {
  const auto param = GetParam();
  EXPECT_EQ(std::ldexp(static_cast<double>(OddSignificand(param.v)),
                       TwoAdicValuation(param.v)),
            param.v);
}

INSTANTIATE_TEST_SUITE_P(
    Values, TwoAdicValuationTest,
    testing::Values(
        TwoAdicValuationTestCase{.v = std::numeric_limits<double>::denorm_min(),
                                 .expected_valuation = -1074},
        TwoAdicValuationTestCase{
            .v = 2.0 * std::numeric_limits<double>::denorm_min(),
            .expected_valuation = -1073},
        TwoAdicValuationTestCase{
            .v = 3.0 * std::numeric_limits<double>::denorm_min(),
            .expected_valuation = -1074},
        TwoAdicValuationTestCase{
            .v = 6.0 * std::numeric_limits<double>::denorm_min(),
            .expected_valuation = -1073},
        TwoAdicValuationTestCase{.v = std::ldexp(1.0, -1023),
                                 .expected_valuation = -1023},
        TwoAdicValuationTestCase{
            .v = std::nextafter(std::numeric_limits<double>::min(), 0.0),
            .expected_valuation = -1074},
        TwoAdicValuationTestCase{.v = std::numeric_limits<double>::min(),
                                 .expected_valuation = -1022},
        TwoAdicValuationTestCase{
            .v = std::nextafter(std::numeric_limits<double>::min(), 1.0),
            .expected_valuation = -1074},
        TwoAdicValuationTestCase{.v = 0.375, .expected_valuation = -3},
        TwoAdicValuationTestCase{.v = 0.5, .expected_valuation = -1},
        TwoAdicValuationTestCase{.v = 0.75, .expected_valuation = -2},
        TwoAdicValuationTestCase{.v = 0.9, .expected_valuation = -53},
        TwoAdicValuationTestCase{.v = 1.0, .expected_valuation = 0},
        TwoAdicValuationTestCase{.v = 1.5, .expected_valuation = -1},
        TwoAdicValuationTestCase{.v = 2.0, .expected_valuation = 1},
        TwoAdicValuationTestCase{.v = 3.0, .expected_valuation = 0},
        TwoAdicValuationTestCase{.v = 12.0, .expected_valuation = 2},
        TwoAdicValuationTestCase{.v = std::ldexp(15625.0, -6),
                                 .expected_valuation = -6},
        TwoAdicValuationTestCase{.v = std::ldexp(1.0, 52) - 0.5,
                                 .expected_valuation = -1},
        TwoAdicValuationTestCase{.v = std::ldexp(1.0, 52),
                                 .expected_valuation = 52},
        TwoAdicValuationTestCase{.v = std::ldexp(1.0, 52) + 1.0,
                                 .expected_valuation = 0},
        TwoAdicValuationTestCase{.v = std::ldexp(1.0, 1023),
                                 .expected_valuation = 1023},
        TwoAdicValuationTestCase{.v = std::numeric_limits<double>::max(),
                                 .expected_valuation = 971}));

TEST(TwoAdicValuationPowersOfTwoTest, AllExponents) {
  for (int exp = -1074; exp <= 1023; ++exp) {
    const double p = FastTwoExp(exp);
    EXPECT_EQ(TwoAdicValuation(p), exp) << exp;
    EXPECT_EQ(TwoAdicValuation(-p), exp) << exp;
  }
}

TEST(HighestPowerOfTwoAtOrBelowTest, BasicTest) {
  EXPECT_EQ(HighestPowerOfTwoAtOrBelow(0.0), std::numeric_limits<int>::min());
  EXPECT_EQ(
      HighestPowerOfTwoAtOrBelow(std::numeric_limits<double>::denorm_min()),
      -1074);
  EXPECT_EQ(HighestPowerOfTwoAtOrBelow(0.25), -2);
  EXPECT_EQ(HighestPowerOfTwoAtOrBelow(0.3), -2);
  EXPECT_EQ(HighestPowerOfTwoAtOrBelow(0.5), -1);
  EXPECT_EQ(HighestPowerOfTwoAtOrBelow(0.9), -1);
  EXPECT_EQ(HighestPowerOfTwoAtOrBelow(1.0), 0);
  EXPECT_EQ(HighestPowerOfTwoAtOrBelow(1.9999999), 0);
  EXPECT_EQ(HighestPowerOfTwoAtOrBelow(2.0 - 1e-15), 0);
  EXPECT_EQ(HighestPowerOfTwoAtOrBelow(2.0), 1);
  EXPECT_EQ(HighestPowerOfTwoAtOrBelow(256.0), 8);
  EXPECT_EQ(HighestPowerOfTwoAtOrBelow(300), 8);
  EXPECT_EQ(HighestPowerOfTwoAtOrBelow(1e3), 9);
  EXPECT_EQ(HighestPowerOfTwoAtOrBelow(1e6), 19);
  EXPECT_EQ(HighestPowerOfTwoAtOrBelow(1e9), 29);
  EXPECT_EQ(HighestPowerOfTwoAtOrBelow(std::numeric_limits<double>::max()),
            1023);
  EXPECT_EQ(HighestPowerOfTwoAtOrBelow(kInf), std::numeric_limits<int>::max());
}

TEST(LowestPowerOfTwoAtOrAboveTest, BasicTest) {
  EXPECT_EQ(LowestPowerOfTwoAtOrAbove(0.0), std::numeric_limits<int>::min());
  EXPECT_EQ(LowestPowerOfTwoAtOrAbove(0.25), -2);
  EXPECT_EQ(LowestPowerOfTwoAtOrAbove(0.3), -1);
  EXPECT_EQ(LowestPowerOfTwoAtOrAbove(0.5), -1);
  EXPECT_EQ(LowestPowerOfTwoAtOrAbove(0.9), 0);
  EXPECT_EQ(LowestPowerOfTwoAtOrAbove(1.0), 0);
  EXPECT_EQ(LowestPowerOfTwoAtOrAbove(1 + 1e-15), 1);
  EXPECT_EQ(LowestPowerOfTwoAtOrAbove(2.0), 1);
  EXPECT_EQ(LowestPowerOfTwoAtOrAbove(2 + 1e-15), 2);
  EXPECT_EQ(LowestPowerOfTwoAtOrAbove(256.0), 8);
  EXPECT_EQ(LowestPowerOfTwoAtOrAbove(300.0), 9);
  EXPECT_EQ(LowestPowerOfTwoAtOrAbove(1e3), 10);
  EXPECT_EQ(LowestPowerOfTwoAtOrAbove(1e6), 20);
  EXPECT_EQ(LowestPowerOfTwoAtOrAbove(1e9), 30);
  EXPECT_EQ(
      LowestPowerOfTwoAtOrAbove(std::numeric_limits<double>::denorm_min()),
      -1074);
  EXPECT_EQ(LowestPowerOfTwoAtOrAbove(std::numeric_limits<double>::max()),
            1024);
  EXPECT_EQ(LowestPowerOfTwoAtOrAbove(kInf), std::numeric_limits<int>::max());
}

TEST(MaxPowerOfTwoExponentWithinBoundTest, BasicAndRoundingBoundaryCases) {
  EXPECT_EQ(MaxPowerOfTwoExponentWithinBound(1.0, 0.0),
            std::numeric_limits<int>::min());
  EXPECT_EQ(MaxPowerOfTwoExponentWithinBound(1.0, -4.0),
            std::numeric_limits<int>::min());
  EXPECT_EQ(MaxPowerOfTwoExponentWithinBound(1.0, kInf),
            std::numeric_limits<int>::max());
  EXPECT_EQ(MaxPowerOfTwoExponentWithinBound(5.0, 4.0), -1);
  EXPECT_EQ(MaxPowerOfTwoExponentWithinBound(5.0, 2.5), -1);
  EXPECT_EQ(MaxPowerOfTwoExponentWithinBound(5.0, FastStepDown(2.5)), -2);
  EXPECT_EQ(MaxPowerOfTwoExponentWithinBound(1.0, 1.0), 0);
  EXPECT_EQ(MaxPowerOfTwoExponentWithinBound(1.0, 8.0), 3);
  EXPECT_EQ(MaxPowerOfTwoExponentWithinBound(1.5, 12.0), 3);
  EXPECT_EQ(MaxPowerOfTwoExponentWithinBound(1.5, FastStepDown(12.0)), 2);
  EXPECT_EQ(MaxPowerOfTwoExponentWithinBound(1.0, FastStepDown(2.0)), 0);
  EXPECT_EQ(MaxPowerOfTwoExponentWithinBound(FastStepUp(3.0), 6.0), 0);
  EXPECT_EQ(MaxPowerOfTwoExponentWithinBound(FastStepDown(3.0), 6.0), 1);
  EXPECT_EQ(MaxPowerOfTwoExponentWithinBound(
                std::numeric_limits<double>::denorm_min(),
                std::numeric_limits<double>::max()),
            2097);
}

TEST(SumAndProdBoundsInfiniteAndDeathTest, NonFiniteOperands) {
  const double kNaN = std::numeric_limits<double>::quiet_NaN();
  EXPECT_EQ(SumBounds(kInf, 5.0), std::make_pair(kInf, kInf));
  EXPECT_EQ(SumBounds(-kInf, -kInf), std::make_pair(-kInf, -kInf));
  EXPECT_EQ(SumBounds(int64_t{-7}, kInf), std::make_pair(kInf, kInf));
  EXPECT_EQ(SumBounds(-kInf, int64_t{7}), std::make_pair(-kInf, -kInf));

  EXPECT_EQ(ProdBounds(kInf, -2.0, PowerOfTwo(5)),
            std::make_pair(-kInf, -kInf));
  EXPECT_EQ(ProdBounds(-kInf, -kInf), std::make_pair(kInf, kInf));
  EXPECT_EQ(ProdBounds(int64_t{-3}, kInf), std::make_pair(-kInf, -kInf));
  EXPECT_EQ(ProdBounds(-kInf, int64_t{-3}), std::make_pair(kInf, kInf));

  EXPECT_DEATH(SumBounds(kNaN, 1.0), "NaN not supported");
  EXPECT_DEATH(SumBounds(int64_t{1}, kNaN), "NaN not supported");
  EXPECT_DEATH(SumBounds(kInf, -kInf), "Inconsistent infinite values in sum");
  EXPECT_DEATH(ProdBounds(kNaN, 1.0), "NaN not supported");
  EXPECT_DEATH(ProdBounds(int64_t{1}, kNaN), "NaN not supported");
  EXPECT_DEATH(ProdBounds(kInf, 0.0), "inf \\* 0 would give NaN");
  EXPECT_DEATH(ProdBounds(0.0, -kInf), "inf \\* 0 would give NaN");
  EXPECT_DEATH(ProdBounds(int64_t{0}, -kInf), "inf \\* 0 would give NaN");
}

TEST(OutwardIntervalHelpersTest, SumProdQuotientAndIntervals) {
  EXPECT_EQ(ExactSumLb(-kInf, 5.0), -kInf);
  EXPECT_EQ(ExactSumUb(5.0, kInf), kInf);
  EXPECT_EQ(ExactSumLb(1.0, -std::ldexp(1.0, -100)), FastStepDown(1.0));
  EXPECT_EQ(ExactSumUb(1.0, std::ldexp(1.0, -100)), FastStepUp(1.0));

  EXPECT_EQ(ExactScaledSumLb(1.0, 2.0, 1.0), 3.0);
  EXPECT_EQ(ExactScaledSumUb(1.0, 2.0, 1.0), 3.0);
  EXPECT_EQ(ExactScaledSumLb(1.0, 2.0, 2.0), 1.5);
  EXPECT_EQ(ExactScaledSumUb(1.0, 2.0, 2.0), 1.5);
  EXPECT_EQ(ExactScaledSumLb(1.0, 2.0, -2.0), -1.5);
  EXPECT_EQ(ExactScaledSumUb(1.0, 2.0, -2.0), -1.5);
  EXPECT_EQ(ExactScaledSumLb(1.0, 0.0, 3.0), 1.0 / 3.0);
  EXPECT_EQ(ExactScaledSumUb(1.0, 0.0, 3.0), FastStepUp(1.0 / 3.0));
  EXPECT_EQ(ExactScaledSumLb(1.0, 0.0, -3.0), -1.0 / 3.0);
  EXPECT_EQ(ExactScaledSumUb(1.0, 0.0, -3.0), FastStepDown(-1.0 / 3.0));
  EXPECT_EQ(ExactScaledSumLb(-kInf, 2.0, 3.0), -kInf);
  EXPECT_EQ(ExactScaledSumLb(-kInf, 2.0, -3.0), kInf);

  EXPECT_EQ(ExactProdLb(-kInf, 2.0), -kInf);
  EXPECT_EQ(ExactProdUb(kInf, 2.0), kInf);
  EXPECT_EQ(RelaxedMulInterval(-kInf, 1.0, 3.0), std::make_pair(-kInf, 3.0));
  EXPECT_EQ(RelaxedMulInterval(-2.0, kInf, -3.0), std::make_pair(-kInf, 6.0));
  EXPECT_EQ(RelaxedMulInterval(-kInf, kInf, 0.0), std::make_pair(0.0, 0.0));

  EXPECT_EQ(ExactQuotientLb(1.0, 3.0), 1.0 / 3.0);
  EXPECT_EQ(ExactQuotientUb(1.0, 3.0), FastStepUp(1.0 / 3.0));
  EXPECT_EQ(ExactQuotientUb(kInf, 3.0), kInf);
  EXPECT_EQ(RelaxedDivInterval(-1.0, 1.0, 3.0),
            std::make_pair(-FastStepUp(1.0 / 3.0), FastStepUp(1.0 / 3.0)));
  EXPECT_EQ(RelaxedDivInterval(-kInf, 6.0, -2.0), std::make_pair(-3.0, kInf));

  TightSum sum;
  sum.Add(1.0).Add(-4.0);
  EXPECT_EQ(MaxAbsScaledTightSum(sum, 2.0), 1.5);
}

TEST(IntervalProdBoundsTest, QuadrantsRoundingAndInfiniteEndpoints) {
  EXPECT_EQ(IntervalProdBounds(2.0, 3.0, 4.0, 5.0), std::make_pair(8.0, 15.0));
  EXPECT_EQ(IntervalProdBounds(-3.0, -2.0, -5.0, -4.0),
            std::make_pair(8.0, 15.0));
  EXPECT_EQ(IntervalProdBounds(2.0, 3.0, -5.0, -4.0),
            std::make_pair(-15.0, -8.0));
  EXPECT_EQ(IntervalProdBounds(-2.0, 3.0, 4.0, 5.0),
            std::make_pair(-10.0, 15.0));
  EXPECT_EQ(IntervalProdBounds(-2.0, 3.0, -5.0, -4.0),
            std::make_pair(-15.0, 10.0));
  EXPECT_EQ(IntervalProdBounds(-2.0, 3.0, -4.0, 5.0),
            std::make_pair(-12.0, 15.0));
  EXPECT_EQ(IntervalProdBounds(-4.0, 2.0, -5.0, 3.0),
            std::make_pair(-12.0, 20.0));

  // Products where IEEE-754 round-to-nearest rounds inward:
  // `(1 + 2^-30)^2 = 1 + 2^-29 + 2^-60`.
  const double u = 1.0 + std::ldexp(1.0, -30);
  const double u_sq_ub = FastStepUp(1.0 + std::ldexp(1.0, -29));
  EXPECT_EQ(IntervalProdBounds(1.0, u, 1.0, u), std::make_pair(1.0, u_sq_ub));
  EXPECT_EQ(IntervalProdBounds(-u, -1.0, 1.0, u),
            std::make_pair(-u_sq_ub, -1.0));
  EXPECT_EQ(IntervalProdBounds(-u, u, -u, u),
            std::make_pair(-u_sq_ub, u_sq_ub));

  // Subnormal underflow and overflow.
  const double kDenormMin = std::numeric_limits<double>::denorm_min();
  const double kMax = std::numeric_limits<double>::max();
  EXPECT_EQ(IntervalProdBounds(0.5, 0.5, kDenormMin, kDenormMin),
            std::make_pair(0.0, kDenormMin));
  EXPECT_EQ(IntervalProdBounds(-0.5, 0.5, kDenormMin, kDenormMin),
            std::make_pair(-kDenormMin, kDenormMin));
  EXPECT_EQ(IntervalProdBounds(2.0, 2.0, kMax, kMax),
            std::make_pair(kMax, kInf));
  EXPECT_EQ(IntervalProdBounds(-2.0, -1.0, kMax, kMax),
            std::make_pair(-kInf, -kMax));

  // Zero and infinite endpoint combinations.
  EXPECT_EQ(IntervalProdBounds(0.0, 0.0, -kInf, kInf),
            std::make_pair(0.0, 0.0));
  EXPECT_EQ(IntervalProdBounds(-kInf, kInf, 0.0, 0.0),
            std::make_pair(0.0, 0.0));
  EXPECT_EQ(IntervalProdBounds(0.0, kInf, -2.0, 0.0),
            std::make_pair(-kInf, 0.0));
  EXPECT_EQ(IntervalProdBounds(0.0, 2.0, -kInf, -3.0),
            std::make_pair(-kInf, 0.0));
  EXPECT_EQ(IntervalProdBounds(-kInf, 1.0, -2.0, 3.0),
            std::make_pair(-kInf, kInf));

  const std::vector<double> values = {-kInf,       -kMax, -3.0, -1.5,
                                      -kDenormMin, -0.0,  0.0,  kDenormMin,
                                      1.5,         3.0,   kMax, kInf};
  const auto corner_bounds = [](double x,
                                double y) -> std::pair<double, double> {
    if (x == 0.0 || y == 0.0) return {0.0, 0.0};
    return ProdBounds(x, y);
  };
  for (double a_lb : values) {
    for (double a_ub : values) {
      if (a_lb > a_ub) continue;
      for (double b_lb : values) {
        for (double b_ub : values) {
          if (b_lb > b_ub) continue;
          const auto [lb, ub] = IntervalProdBounds(a_lb, a_ub, b_lb, b_ub);
          EXPECT_LE(lb, ub);
          if (lb == 0.0) EXPECT_FALSE(std::signbit(lb));
          if (ub == 0.0) EXPECT_FALSE(std::signbit(ub));
          EXPECT_EQ(IntervalProdBounds(b_lb, b_ub, a_lb, a_ub),
                    std::make_pair(lb, ub));
          const double neg_lb = ub == 0.0 ? 0.0 : -ub;
          const double neg_ub = lb == 0.0 ? 0.0 : -lb;
          EXPECT_EQ(IntervalProdBounds(-a_ub, -a_lb, b_lb, b_ub),
                    std::make_pair(neg_lb, neg_ub));
          if (b_lb == b_ub && std::isfinite(b_lb)) {
            EXPECT_EQ(std::make_pair(lb, ub),
                      RelaxedMulInterval(a_lb, a_ub, b_lb));
          }
          const auto c1 = corner_bounds(a_lb, b_lb);
          const auto c2 = corner_bounds(a_lb, b_ub);
          const auto c3 = corner_bounds(a_ub, b_lb);
          const auto c4 = corner_bounds(a_ub, b_ub);
          EXPECT_EQ(lb, std::min(std::min(c1.first, c2.first),
                                 std::min(c3.first, c4.first)));
          EXPECT_EQ(ub, std::max(std::max(c1.second, c2.second),
                                 std::max(c3.second, c4.second)));
        }
      }
    }
  }
}

}  // namespace
}  // namespace operations_research
