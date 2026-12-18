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

#include "ortools/sat/presolve/2d_rectangle_presolve.h"

#include <algorithm>
#include <array>
#include <iostream>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/random/bit_gen_ref.h"
#include "absl/random/random.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"
#include "gtest/gtest.h"
#include "ortools/base/gmock.h"
#include "ortools/base/log_severity.h"
#include "ortools/graph/connected_components.h"
#include "ortools/sat/2d_orthogonal_packing_testing.h"
#include "ortools/sat/diffn_util.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/sat_status.h"

namespace operations_research {
namespace sat {
namespace {

using ::testing::ElementsAre;
using ::testing::IsEmpty;

std::vector<Rectangle> BuildFromAsciiArt(std::string_view input) {
  std::vector<Rectangle> rectangles;
  std::vector<std::string_view> lines = absl::StrSplit(input, '\n');
  const int num_lines = lines.size();
  for (int i = 0; i < lines.size(); i++) {
    for (int j = 0; j < lines[i].size(); j++) {
      if (lines[i][j] != ' ') {
        rectangles.push_back({.x_min = j,
                              .x_max = j + 1,
                              .y_min = 2 * num_lines - 2 * i,
                              .y_max = 2 * num_lines - 2 * i + 2});
      }
    }
  }
  std::vector<Rectangle> empty;
  ReduceNumberofBoxesGreedy(&rectangles, &empty);
  return rectangles;
}

TEST(RectanglePresolve, Basic) {
  std::vector<Rectangle> input = BuildFromAsciiArt(R"(
        ***********   ***********
        ***********   ***********
        ***********   ***********


        ***********   ***********
        ***********   ***********
        ***********   ***********
  )");
  // Note that a single naive pass over the fixed rectangles' gaps would not
  // fill the middle region.
  std::vector<RectangleInRange> input_in_range;
  // Add a single object that is too large to fit between the fixed boxes.
  input_in_range.push_back(
      {.box_index = 0,
       .bounding_area = {.x_min = 0, .x_max = 80, .y_min = 0, .y_max = 80},
       .x_size = 5,
       .y_size = 5});

  EXPECT_EQ(PresolveFixed2dRectangles(input_in_range, &input), kModified);
  EXPECT_EQ(input.size(), 1);
}

TEST(RectanglePresolve, Trim) {
  std::vector<Rectangle> input = {
      {.x_min = 0, .x_max = 5, .y_min = 0, .y_max = 5}};
  std::vector<RectangleInRange> input_in_range;
  input_in_range.push_back(
      {.box_index = 0,
       .bounding_area = {.x_min = 1, .x_max = 80, .y_min = 1, .y_max = 80},
       .x_size = 5,
       .y_size = 5});

  EXPECT_EQ(PresolveFixed2dRectangles(input_in_range, &input), kModified);
  EXPECT_THAT(input, ElementsAre(Rectangle{
                         .x_min = 1, .x_max = 5, .y_min = 1, .y_max = 5}));
}

TEST(RectanglePresolve, FillBoundingBoxEdge) {
  std::vector<Rectangle> input = {
      {.x_min = 1, .x_max = 5, .y_min = 1, .y_max = 5}};
  std::vector<RectangleInRange> input_in_range;
  input_in_range.push_back(
      {.box_index = 0,
       .bounding_area = {.x_min = 0, .x_max = 80, .y_min = 0, .y_max = 80},
       .x_size = 5,
       .y_size = 5});

  EXPECT_EQ(PresolveFixed2dRectangles(input_in_range, &input), kModified);
  EXPECT_THAT(input, ElementsAre(Rectangle{
                         .x_min = 0, .x_max = 5, .y_min = 0, .y_max = 5}));
}

TEST(RectanglePresolve, UseAreaNotOccupiable) {
  std::vector<Rectangle> input = {
      {.x_min = 20, .x_max = 25, .y_min = 0, .y_max = 5}};
  std::vector<RectangleInRange> input_in_range;
  input_in_range.push_back(
      {.box_index = 0,
       .bounding_area = {.x_min = 0, .x_max = 10, .y_min = 0, .y_max = 10},
       .x_size = 5,
       .y_size = 5});
  input_in_range.push_back(
      {.box_index = 1,
       .bounding_area = {.x_min = 0, .x_max = 15, .y_min = 0, .y_max = 10},
       .x_size = 5,
       .y_size = 5});
  input_in_range.push_back(
      {.box_index = 1,
       .bounding_area = {.x_min = 25, .x_max = 100, .y_min = 0, .y_max = 10},
       .x_size = 5,
       .y_size = 5});

  EXPECT_EQ(PresolveFixed2dRectangles(input_in_range, &input), kModified);
  EXPECT_THAT(input, ElementsAre(Rectangle{
                         .x_min = 15, .x_max = 25, .y_min = 0, .y_max = 10}));
}

TEST(RectanglePresolve, RemoveOutsideBB) {
  std::vector<Rectangle> input = {
      {.x_min = 0, .x_max = 5, .y_min = 0, .y_max = 5}};
  std::vector<RectangleInRange> input_in_range;
  input_in_range.push_back(
      {.box_index = 0,
       .bounding_area = {.x_min = 5, .x_max = 80, .y_min = 5, .y_max = 80},
       .x_size = 5,
       .y_size = 5});

  EXPECT_EQ(PresolveFixed2dRectangles(input_in_range, &input), kModified);
  EXPECT_THAT(input, IsEmpty());
}

TEST(RectanglePresolve, RandomTest) {
  constexpr int kFixedRectangleSize = 10;
  constexpr int kNumRuns = DEBUG_MODE ? 100 : 1000;
  absl::BitGen bit_gen;

  for (int run = 0; run < kNumRuns; ++run) {
    // Start by generating a feasible problem that we know the solution with
    // some items fixed.
    std::vector<Rectangle> input =
        GenerateNonConflictingRectanglesWithPacking({100, 100}, 40, bit_gen);
    std::shuffle(input.begin(), input.end(), bit_gen);
    absl::Span<const Rectangle> fixed_rectangles =
        absl::MakeConstSpan(input).subspan(0, kFixedRectangleSize);
    absl::Span<const Rectangle> other_rectangles =
        absl::MakeSpan(input).subspan(kFixedRectangleSize);
    std::vector<Rectangle> new_fixed_rectangles(fixed_rectangles.begin(),
                                                fixed_rectangles.end());
    const std::vector<RectangleInRange> input_in_range =
        MakeItemsFromRectangles(other_rectangles, 0.6, bit_gen);

    // Presolve the fixed items.
    PresolveFixed2dRectangles(input_in_range, &new_fixed_rectangles);
    if (run == 0) {
      LOG(INFO) << "Presolved:\n"
                << RenderDot(std::nullopt, fixed_rectangles) << "To:\n"
                << RenderDot(std::nullopt, new_fixed_rectangles);
    }

    if (new_fixed_rectangles.size() > fixed_rectangles.size()) {
      LOG(FATAL) << "Presolved:\n"
                 << RenderDot(std::nullopt, fixed_rectangles) << "To:\n"
                 << RenderDot(std::nullopt, new_fixed_rectangles);
    }
    CHECK_LE(new_fixed_rectangles.size(), fixed_rectangles.size());

    // Check if the original solution is still a solution.
    std::vector<Rectangle> all_rectangles(new_fixed_rectangles.begin(),
                                          new_fixed_rectangles.end());
    all_rectangles.insert(all_rectangles.end(), other_rectangles.begin(),
                          other_rectangles.end());
    for (int i = 0; i < all_rectangles.size(); ++i) {
      for (int j = i + 1; j < all_rectangles.size(); ++j) {
        CHECK(all_rectangles[i].IsDisjoint(all_rectangles[j]))
            << RenderDot(std::nullopt, {all_rectangles[i], all_rectangles[j]});
      }
    }
  }
}

class Neighbours {
 public:
  class CompareClockwise {
   public:
    explicit CompareClockwise(EdgePosition edge) : edge_(edge) {}

    bool operator()(const Rectangle& a, const Rectangle& b) const {
      switch (edge_) {
        case EdgePosition::BOTTOM:
          return std::tie(a.x_min, a.x_max) > std::tie(b.x_min, b.x_max);
        case EdgePosition::TOP:
          return std::tie(a.x_min, a.x_max) < std::tie(b.x_min, b.x_max);
        case EdgePosition::LEFT:
          return std::tie(a.y_min, a.y_max) < std::tie(b.y_min, b.y_max);
        case EdgePosition::RIGHT:
          return std::tie(a.y_min, a.y_max) > std::tie(b.y_min, b.y_max);
      }
      LOG(FATAL) << "Invalid edge position: " << static_cast<int>(edge_);
    }
    EdgePosition edge_;
  };

  Neighbours(absl::Span<const Rectangle> rectangles,
             absl::Span<const std::tuple<int, EdgePosition, int>> neighbors) {
    for (int edge = 0; edge < 4; ++edge) {
      neighbors_[edge].resize(rectangles.size());
    }
    for (const auto& [box_index, edge, neighbor] : neighbors) {
      neighbors_[edge][box_index].push_back(neighbor);
    }
    for (int edge = 0; edge < 4; ++edge) {
      for (std::vector<int>& box_neighbors : neighbors_[edge]) {
        absl::c_sort(box_neighbors, [&rectangles, edge](int a, int b) {
          return CompareClockwise(static_cast<EdgePosition>(edge))(
              rectangles[a], rectangles[b]);
        });
      }
    }
  }

  absl::Span<const int> GetSortedNeighbors(int rectangle_index,
                                           EdgePosition edge) const {
    return neighbors_[edge][rectangle_index];
  }

 private:
  std::vector<std::vector<int>> neighbors_[4];
};

Neighbours NaiveBuildNeighboursGraph(absl::Span<const Rectangle> rectangles) {
  auto interval_intersect = [](IntegerValue begin1, IntegerValue end1,
                               IntegerValue begin2, IntegerValue end2) {
    return std::max(begin1, begin2) < std::min(end1, end2);
  };
  std::vector<std::tuple<int, EdgePosition, int>> neighbors;
  for (int i = 0; i < rectangles.size(); ++i) {
    for (int j = 0; j < rectangles.size(); ++j) {
      if (i == j) continue;
      const Rectangle& r1 = rectangles[i];
      const Rectangle& r2 = rectangles[j];
      if (r1.x_min == r2.x_max &&
          interval_intersect(r1.y_min, r1.y_max, r2.y_min, r2.y_max)) {
        neighbors.push_back({i, EdgePosition::LEFT, j});
        neighbors.push_back({j, EdgePosition::RIGHT, i});
      }
      if (r1.y_min == r2.y_max &&
          interval_intersect(r1.x_min, r1.x_max, r2.x_min, r2.x_max)) {
        neighbors.push_back({i, EdgePosition::BOTTOM, j});
        neighbors.push_back({j, EdgePosition::TOP, i});
      }
    }
  }
  return Neighbours(rectangles, neighbors);
}

std::vector<std::vector<int>> CanonicalizeComponents(
    std::vector<std::vector<int>> components) {
  for (std::vector<int>& component : components) {
    absl::c_sort(component);
  }
  absl::c_sort(components);
  return components;
}

std::vector<std::vector<int>> NaiveSplitInConnectedComponents(
    absl::Span<const Rectangle> rectangles) {
  auto interval_intersect = [](IntegerValue begin1, IntegerValue end1,
                               IntegerValue begin2, IntegerValue end2) {
    return std::max(begin1, begin2) < std::min(end1, end2);
  };
  DenseConnectedComponentsFinder union_find;
  union_find.SetNumberOfNodes(rectangles.size());
  for (int i = 0; i < rectangles.size(); ++i) {
    for (int j = i + 1; j < rectangles.size(); ++j) {
      const Rectangle& r1 = rectangles[i];
      const Rectangle& r2 = rectangles[j];
      if ((r1.x_min == r2.x_max || r1.x_max == r2.x_min) &&
          interval_intersect(r1.y_min, r1.y_max, r2.y_min, r2.y_max)) {
        union_find.AddEdge(i, j);
      } else if ((r1.y_min == r2.y_max || r1.y_max == r2.y_min) &&
                 interval_intersect(r1.x_min, r1.x_max, r2.x_min, r2.x_max)) {
        union_find.AddEdge(i, j);
      }
    }
  }
  std::vector<std::vector<int>> components(union_find.GetNumberOfComponents());
  const std::vector<int> component_ids = union_find.GetComponentIds();
  for (int i = 0; i < rectangles.size(); ++i) {
    components[component_ids[i]].push_back(i);
  }
  return components;
}

std::string RenderContour(std::optional<Rectangle> bb,
                          absl::Span<const Rectangle> rectangles,
                          const ShapePath& path) {
  const std::vector<std::string> colors = {"red",  "green",  "blue",
                                           "cyan", "yellow", "purple"};
  std::stringstream ss;
  ss << "  edge[headclip=false, tailclip=false, penwidth=30];\n";
  for (int i = 0; i < path.step_points.size(); ++i) {
    std::pair<IntegerValue, IntegerValue> p = path.step_points[i];
    ss << "  p" << i << "[pos=\"" << 2 * p.first << "," << 2 * p.second
       << "!\" shape=point]\n";
    ss << "  p" << i << "->p" << ((i + 1) % path.step_points.size()) << "\n";
  }
  return RenderDot(bb, rectangles, ss.str());
}

TEST(SplitInConnectedComponentsTest, Simple) {
  const std::vector<Rectangle> rectangles = {
      {.x_min = 0, .x_max = 10, .y_min = 0, .y_max = 10},
      {.x_min = 10, .x_max = 20, .y_min = 0, .y_max = 10},
      {.x_min = 0, .x_max = 10, .y_min = 10, .y_max = 20},
      {.x_min = 30, .x_max = 40, .y_min = 0, .y_max = 10}};
  EXPECT_THAT(CanonicalizeComponents(SplitInConnectedComponents(rectangles)),
              ElementsAre(ElementsAre(0, 1, 2), ElementsAre(3)));
}

TEST(SplitInConnectedComponentsTest, NeighborsAroundCorner) {
  const std::vector<Rectangle> rectangles = {
      {.x_min = 0, .x_max = 10, .y_min = 0, .y_max = 10},
      {.x_min = 10, .x_max = 20, .y_min = 10, .y_max = 20}};
  EXPECT_THAT(CanonicalizeComponents(SplitInConnectedComponents(rectangles)),
              ElementsAre(ElementsAre(0), ElementsAre(1)));
}

TEST(SplitInConnectedComponentsTest, RandomTest) {
  constexpr int kNumRuns = 100;
  absl::BitGen bit_gen;

  for (int run = 0; run < kNumRuns; ++run) {
    std::vector<Rectangle> input =
        GenerateNonConflictingRectanglesWithPacking({100, 100}, 60, bit_gen);
    std::shuffle(input.begin(), input.end(), bit_gen);
    EXPECT_EQ(CanonicalizeComponents(SplitInConnectedComponents(input)),
              CanonicalizeComponents(NaiveSplitInConnectedComponents(input)));
  }
}

struct ContourPoint {
  IntegerValue x;
  IntegerValue y;
  int next_box_index;
  EdgePosition next_direction;

  bool operator==(const ContourPoint& other) const = default;
};

// This function runs in O(log N).
ContourPoint NextByClockwiseOrder(const ContourPoint& point,
                                  absl::Span<const Rectangle> rectangles,
                                  const Neighbours& neighbours) {
  // This algorithm is very verbose, but it is about handling four cases. In the
  // schema below,  "-->" is the current direction, "X" the next point and
  // the dashed arrow the next direction.
  //
  // Case 1:
  //              ++++++++
  //            ^ ++++++++
  //            : ++++++++
  //            : ++++++++
  //              ++++++++
  //     --->   X ++++++++
  // ******************
  // ******************
  // ******************
  // ******************
  //
  // Case 2:
  //            ^ ++++++++
  //            : ++++++++
  //            : ++++++++
  //              ++++++++
  //    --->    X ++++++++
  // *************++++++++
  // *************++++++++
  // *************
  // *************
  //
  // Case 3:
  //    --->    X   ...>
  // *************++++++++
  // *************++++++++
  // *************++++++++
  // *************++++++++
  //
  // Case 4:
  //     --->      X
  // ************* :
  // ************* :
  // ************* :
  // ************* \/
  ContourPoint result;
  const Rectangle& cur_rectangle = rectangles[point.next_box_index];

  EdgePosition cur_edge;
  bool clockwise;
  // Much of the code below needs to know two things: in which direction we are
  // going and what edge of which rectangle we are touching. For example, in the
  // "Case 4" drawing above we are going RIGHT and touching the TOP edge of the
  // current rectangle. This switch statement finds this `cur_edge`.
  switch (point.next_direction) {
    case EdgePosition::TOP:
      if (cur_rectangle.x_max == point.x) {
        cur_edge = EdgePosition::RIGHT;
        clockwise = false;
      } else {
        cur_edge = EdgePosition::LEFT;
        clockwise = true;
      }
      break;
    case EdgePosition::BOTTOM:
      if (cur_rectangle.x_min == point.x) {
        cur_edge = EdgePosition::LEFT;
        clockwise = false;
      } else {
        cur_edge = EdgePosition::RIGHT;
        clockwise = true;
      }
      break;
    case EdgePosition::LEFT:
      if (cur_rectangle.y_max == point.y) {
        cur_edge = EdgePosition::TOP;
        clockwise = false;
      } else {
        cur_edge = EdgePosition::BOTTOM;
        clockwise = true;
      }
      break;
    case EdgePosition::RIGHT:
      if (cur_rectangle.y_min == point.y) {
        cur_edge = EdgePosition::BOTTOM;
        clockwise = false;
      } else {
        cur_edge = EdgePosition::TOP;
        clockwise = true;
      }
      break;
  }

  // Test case 1. We need to find the next box after the current point in the
  // edge we are following in the current direction.
  const auto cur_edge_neighbors =
      neighbours.GetSortedNeighbors(point.next_box_index, cur_edge);

  const Rectangle fake_box_for_lower_bound = {
      .x_min = point.x, .x_max = point.x, .y_min = point.y, .y_max = point.y};
  const auto clockwise_cmp = Neighbours::CompareClockwise(cur_edge);
  auto it = absl::c_lower_bound(
      cur_edge_neighbors, -1,
      [&fake_box_for_lower_bound, rectangles, clockwise_cmp, clockwise](int a,
                                                                        int b) {
        const Rectangle& rectangle_a =
            (a == -1 ? fake_box_for_lower_bound : rectangles[a]);
        const Rectangle& rectangle_b =
            (b == -1 ? fake_box_for_lower_bound : rectangles[b]);
        if (clockwise) {
          return clockwise_cmp(rectangle_a, rectangle_b);
        } else {
          return clockwise_cmp(rectangle_b, rectangle_a);
        }
      });

  if (it != cur_edge_neighbors.end()) {
    // We found a box in the current edge. We are in case 1.
    result.next_box_index = *it;
    const Rectangle& next_rectangle = rectangles[*it];
    switch (point.next_direction) {
      case EdgePosition::TOP:
        result.x = point.x;
        result.y = next_rectangle.y_min;
        if (cur_edge == EdgePosition::LEFT) {
          result.next_direction = EdgePosition::LEFT;
        } else {
          result.next_direction = EdgePosition::RIGHT;
        }
        break;
      case EdgePosition::BOTTOM:
        result.x = point.x;
        result.y = next_rectangle.y_max;
        if (cur_edge == EdgePosition::LEFT) {
          result.next_direction = EdgePosition::LEFT;
        } else {
          result.next_direction = EdgePosition::RIGHT;
        }
        break;
      case EdgePosition::LEFT:
        result.y = point.y;
        result.x = next_rectangle.x_max;
        if (cur_edge == EdgePosition::TOP) {
          result.next_direction = EdgePosition::TOP;
        } else {
          result.next_direction = EdgePosition::BOTTOM;
        }
        break;
      case EdgePosition::RIGHT:
        result.y = point.y;
        result.x = next_rectangle.x_min;
        if (cur_edge == EdgePosition::TOP) {
          result.next_direction = EdgePosition::TOP;
        } else {
          result.next_direction = EdgePosition::BOTTOM;
        }
        break;
    }
    return result;
  }

  // We now know we are not in Case 1, so know the next (x, y) position: it is
  // the corner of the current rectangle in the direction we are going.
  switch (point.next_direction) {
    case EdgePosition::TOP:
      result.x = point.x;
      result.y = cur_rectangle.y_max;
      break;
    case EdgePosition::BOTTOM:
      result.x = point.x;
      result.y = cur_rectangle.y_min;
      break;
    case EdgePosition::LEFT:
      result.x = cur_rectangle.x_min;
      result.y = point.y;
      break;
    case EdgePosition::RIGHT:
      result.x = cur_rectangle.x_max;
      result.y = point.y;
      break;
  }

  // Case 2 and 3.
  const auto next_edge_neighbors =
      neighbours.GetSortedNeighbors(point.next_box_index, point.next_direction);
  if (!next_edge_neighbors.empty()) {
    // We are looking for the neighbor on the edge of the current box.
    const int candidate_index =
        clockwise ? next_edge_neighbors.front() : next_edge_neighbors.back();
    const Rectangle& next_rectangle = rectangles[candidate_index];
    switch (point.next_direction) {
      case EdgePosition::TOP:
      case EdgePosition::BOTTOM:
        if (next_rectangle.x_min < point.x && point.x < next_rectangle.x_max) {
          // Case 2
          result.next_box_index = candidate_index;
          if (cur_edge == EdgePosition::LEFT) {
            result.next_direction = EdgePosition::LEFT;
          } else {
            result.next_direction = EdgePosition::RIGHT;
          }
          return result;
        } else if (next_rectangle.x_min == point.x &&
                   cur_edge == EdgePosition::LEFT) {
          // Case 3
          result.next_box_index = candidate_index;
          result.next_direction = point.next_direction;
          return result;
        } else if (next_rectangle.x_max == point.x &&
                   cur_edge == EdgePosition::RIGHT) {
          // Case 3
          result.next_box_index = candidate_index;
          result.next_direction = point.next_direction;
          return result;
        }
        break;
      case EdgePosition::LEFT:
      case EdgePosition::RIGHT:
        if (next_rectangle.y_min < point.y && point.y < next_rectangle.y_max) {
          result.next_box_index = candidate_index;
          if (cur_edge == EdgePosition::TOP) {
            result.next_direction = EdgePosition::TOP;
          } else {
            result.next_direction = EdgePosition::BOTTOM;
          }
          return result;
        } else if (next_rectangle.y_max == point.y &&
                   cur_edge == EdgePosition::TOP) {
          result.next_box_index = candidate_index;
          result.next_direction = point.next_direction;
          return result;
        } else if (next_rectangle.y_min == point.y &&
                   cur_edge == EdgePosition::BOTTOM) {
          result.next_box_index = candidate_index;
          result.next_direction = point.next_direction;
          return result;
        }
        break;
    }
  }

  // Now we must be in case 4.
  result.next_box_index = point.next_box_index;
  switch (point.next_direction) {
    case EdgePosition::TOP:
    case EdgePosition::BOTTOM:
      if (cur_edge == EdgePosition::LEFT) {
        result.next_direction = EdgePosition::RIGHT;
      } else {
        result.next_direction = EdgePosition::LEFT;
      }
      break;
    case EdgePosition::LEFT:
    case EdgePosition::RIGHT:
      if (cur_edge == EdgePosition::TOP) {
        result.next_direction = EdgePosition::BOTTOM;
      } else {
        result.next_direction = EdgePosition::TOP;
      }
      break;
  }
  return result;
}

struct NaiveShapePath {
  std::vector<std::pair<IntegerValue, IntegerValue>> step_points;
  std::vector<int> touching_box_index;
};

// Returns a path delimiting a boundary of the union of a set of rectangles. It
// should work for both the exterior boundary and the boundaries of the holes
// inside the union. The path will start on `starting_point` and follow the
// boundary in clockwise order.
//
// `starting_point` should be a point in the boundary and `starting_box_index`
// the index of a rectangle with one edge containing `starting_point`.
//
// The resulting `path` satisfies:
// - path.step_points.front() == path.step_points.back() == starting_point
// - path.touching_box_index.front() == path.touching_box_index.back() ==
//                                   == starting_box_index
//
NaiveShapePath TraceBoundary(
    const std::pair<IntegerValue, IntegerValue>& starting_step_point,
    int starting_box_index, absl::Span<const Rectangle> rectangles,
    const Neighbours& neighbours) {
  // First find which direction we need to go to follow the border in the
  // clockwise order.
  const Rectangle& initial_rec = rectangles[starting_box_index];
  bool touching_edge[4];
  touching_edge[EdgePosition::LEFT] =
      initial_rec.x_min == starting_step_point.first;
  touching_edge[EdgePosition::RIGHT] =
      initial_rec.x_max == starting_step_point.first;
  touching_edge[EdgePosition::TOP] =
      initial_rec.y_max == starting_step_point.second;
  touching_edge[EdgePosition::BOTTOM] =
      initial_rec.y_min == starting_step_point.second;

  EdgePosition next_direction;
  if (touching_edge[EdgePosition::LEFT]) {
    if (touching_edge[EdgePosition::TOP]) {
      next_direction = EdgePosition::RIGHT;
    } else {
      next_direction = EdgePosition::TOP;
    }
  } else if (touching_edge[EdgePosition::RIGHT]) {
    if (touching_edge[EdgePosition::BOTTOM]) {
      next_direction = EdgePosition::LEFT;
    } else {
      next_direction = EdgePosition::BOTTOM;
    }
  } else if (touching_edge[EdgePosition::TOP]) {
    next_direction = EdgePosition::RIGHT;
  } else if (touching_edge[EdgePosition::BOTTOM]) {
    next_direction = EdgePosition::LEFT;
  } else {
    LOG(FATAL)
        << "TraceBoundary() got a `starting_step_point` that is not on an edge "
           "of the rectangle of `starting_box_index`. This is not allowed.";
  }
  const ContourPoint starting_point = {.x = starting_step_point.first,
                                       .y = starting_step_point.second,
                                       .next_box_index = starting_box_index,
                                       .next_direction = next_direction};
  NaiveShapePath result;
  for (ContourPoint point = starting_point; true;
       point = NextByClockwiseOrder(point, rectangles, neighbours)) {
    if (result.step_points.size() > 3 &&
        result.step_points.back() == result.step_points.front() &&
        point.x == result.step_points[1].first &&
        point.y == result.step_points[1].second) {
      result.step_points.pop_back();
      result.touching_box_index.pop_back();
      break;
    }
    if (!result.step_points.empty() &&
        point.x == result.step_points.back().first &&
        point.y == result.step_points.back().second) {
      // There is a special corner-case of the algorithm using the neighbours.
      // Consider the following set-up:
      //
      // ******** |
      // ******** |
      // ******** +---->
      // ########++++++++
      // ########++++++++
      // ########++++++++
      //
      // In this case, the only way the algorithm could reach the "+" box is via
      // the "#" box, which doesn't contribute to the path. The algorithm
      // returns a technically correct zero-size interval, which might be useful
      // for callers that want to count the "#" box as visited, but this is not
      // our case.
      result.touching_box_index.back() = point.next_box_index;
    } else {
      result.touching_box_index.push_back(point.next_box_index);
      result.step_points.push_back({point.x, point.y});
    }
  }
  return result;
}

std::string RenderShapes(std::optional<Rectangle> bb,
                         absl::Span<const Rectangle> rectangles,
                         absl::Span<const SingleShape> shapes,
                         std::string_view extra_dot_payload = "") {
  const std::vector<std::string> colors = {"black", "white",  "orange",
                                           "cyan",  "yellow", "purple"};
  std::stringstream ss;
  ss << "  edge[headclip=false, tailclip=false, penwidth=40];\n";
  int count = 0;
  for (int i = 0; i < shapes.size(); ++i) {
    std::string_view shape_color = colors[i % colors.size()];
    for (int j = 0; j < shapes[i].boundary.step_points.size(); ++j) {
      std::pair<IntegerValue, IntegerValue> p =
          shapes[i].boundary.step_points[j];
      ss << "  p" << count << "[pos=\"" << 2 * p.first << "," << 2 * p.second
         << "!\" shape=point]\n";
      if (j != shapes[i].boundary.step_points.size() - 1) {
        ss << "  p" << count << "->p" << count + 1 << " [color=\""
           << shape_color << "\"];\n";
      }
      ++count;
    }
    for (const ShapePath& hole : shapes[i].holes) {
      for (int j = 0; j < hole.step_points.size(); ++j) {
        std::pair<IntegerValue, IntegerValue> p = hole.step_points[j];
        ss << "  p" << count << "[pos=\"" << 2 * p.first << "," << 2 * p.second
           << "!\" shape=point]\n";
        if (j != hole.step_points.size() - 1) {
          ss << "  p" << count << "->p" << count + 1 << " [color=\""
             << shape_color << "\", penwidth=20];\n";
        }
        ++count;
      }
    }
  }

  ss << extra_dot_payload;

  return RenderDot(bb, rectangles, ss.str());
}

std::string RenderCuts(const std::array<std::vector<PolygonCut>, 4>& cuts) {
  std::stringstream ss;

  // Distinct colors for TOP, RIGHT, BOTTOM, LEFT
  const std::string_view cut_colors[] = {"red", "blue", "green", "magenta"};

  for (int dir = 0; dir < 4; ++dir) {
    for (int i = 0; i < cuts[dir].size(); ++i) {
      const auto& cut = cuts[dir][i];

      // Give nodes unique names to avoid colliding with RenderShapes' 'p' nodes
      ss << "  cut_" << dir << "_" << i << "_start[pos=\""
         << 2 * cut.start.first << "," << 2 * cut.start.second
         << "!\" shape=point width=0 height=0]\n";

      ss << "  cut_" << dir << "_" << i << "_end[pos=\"" << 2 * cut.end.first
         << "," << 2 * cut.end.second << "!\" shape=point width=0 height=0]\n";

      // Use penwidth=15 so it's thinner than boundaries, and dashed so we can
      // see through it
      ss << "  cut_" << dir << "_" << i << "_start->cut_" << dir << "_" << i
         << "_end"
         << " [color=\"" << cut_colors[dir]
         << "\", penwidth=15, style=dashed];\n";
    }
  }
  return ss.str();
}

std::vector<std::pair<IntegerValue, IntegerValue>> SimplifyCollinearPoints(
    absl::Span<const std::pair<IntegerValue, IntegerValue>> points) {
  std::vector<std::pair<IntegerValue, IntegerValue>> result;
  const int n = points.size();
  for (int i = 0; i < n; ++i) {
    const auto& prev = points[(i + n - 1) % n];
    const auto& cur = points[i];
    const auto& next = points[(i + 1) % n];
    const bool same_x = (prev.first == cur.first) && (cur.first == next.first);
    const bool same_y =
        (prev.second == cur.second) && (cur.second == next.second);
    if (!same_x && !same_y) {
      result.push_back(cur);
    }
  }
  return result;
}

int FindStartingBoxForMinVertexSegment(
    const std::pair<IntegerValue, IntegerValue>& p0,
    const std::pair<IntegerValue, IntegerValue>& p1,
    absl::Span<const Rectangle> rectangles) {
  const bool going_up = (p1.first == p0.first && p1.second > p0.second);
  const bool going_right = (p1.second == p0.second && p1.first > p0.first);
  CHECK(going_up || going_right);
  for (int i = 0; i < rectangles.size(); ++i) {
    const Rectangle& r = rectangles[i];
    if (going_up && r.x_min == p0.first && r.y_min == p0.second) {
      return i;
    }
    if (going_right && r.y_max == p0.second && r.x_min <= p0.first &&
        p0.first < r.x_max) {
      return i;
    }
  }
  LOG(FATAL) << "No rectangle found touching starting segment.";
}

TEST(ContourTest, Random) {
  constexpr int kNumRuns = 100;
  absl::BitGen bit_gen;

  for (int run = 0; run < kNumRuns; ++run) {
    // Start by generating a feasible problem that we know the solution with
    // some items fixed.
    std::vector<Rectangle> input =
        GenerateNonConflictingRectanglesWithPacking({100, 100}, 60, bit_gen);
    std::shuffle(input.begin(), input.end(), bit_gen);
    const int num_fixed_rectangles = input.size() * 2 / 3;
    const absl::Span<const Rectangle> fixed_rectangles =
        absl::MakeConstSpan(input).subspan(0, num_fixed_rectangles);
    const absl::Span<const Rectangle> other_rectangles =
        absl::MakeSpan(input).subspan(num_fixed_rectangles);
    const std::vector<RectangleInRange> input_in_range =
        MakeItemsFromRectangles(other_rectangles, 0.6, bit_gen);

    const Neighbours neighbours = NaiveBuildNeighboursGraph(fixed_rectangles);
    const auto components = SplitInConnectedComponents(fixed_rectangles);
    const Rectangle bb = {.x_min = 0, .x_max = 100, .y_min = 0, .y_max = 100};

    const std::vector<SingleShape> shapes = BoxesToShapes(fixed_rectangles);
    EXPECT_EQ(shapes.size(), components.size());

    // A helper lambda to test any ShapePath (boundary or hole).
    auto verify_path = [&](const ShapePath& path,
                           const std::string& path_name) {
      if (path.step_points.empty()) return;
      ASSERT_GE(path.step_points.size(), 4);

      const int start_box = FindStartingBoxForMinVertexSegment(
          path.step_points[0], path.step_points[1], fixed_rectangles);
      const NaiveShapePath expected_raw = TraceBoundary(
          path.step_points[0], start_box, fixed_rectangles, neighbours);
      const ShapePath expected_path = {
          .step_points = SimplifyCollinearPoints(expected_raw.step_points)};

      if (path.step_points != expected_path.step_points) {
        LOG(ERROR) << "Fast algo (" << path_name << "):\n"
                   << RenderContour(bb, fixed_rectangles, path);
        LOG(ERROR) << "Naive algo (" << path_name << "):\n"
                   << RenderContour(bb, fixed_rectangles, expected_path);
        LOG(FATAL) << "Found different solutions between naive and fast algo!";
      }
      EXPECT_EQ(path.step_points, expected_path.step_points);
    };

    // Test both the exterior boundaries AND the internal holes.
    for (const SingleShape& shape : shapes) {
      verify_path(shape.boundary, "Exterior Boundary");
      for (int i = 0; i < shape.holes.size(); ++i) {
        verify_path(shape.holes[i], absl::StrCat("Hole ", i));
      }
    }
    if (run == 0) {
      LOG(INFO) << RenderShapes(bb, fixed_rectangles, shapes);
    }
  }
}

TEST(ContourTest, SimpleShapes) {
  std::vector<Rectangle> rectangles = {
      {.x_min = 0, .x_max = 10, .y_min = 10, .y_max = 20},
      {.x_min = 3, .x_max = 8, .y_min = 0, .y_max = 10}};
  NaiveShapePath shape = TraceBoundary({0, 20}, 0, rectangles,
                                       NaiveBuildNeighboursGraph(rectangles));
  EXPECT_THAT(shape.touching_box_index, ElementsAre(0, 0, 0, 1, 1, 1, 0, 0));
  EXPECT_THAT(shape.step_points,
              ElementsAre(std::make_pair(0, 20), std::make_pair(10, 20),
                          std::make_pair(10, 10), std::make_pair(8, 10),
                          std::make_pair(8, 0), std::make_pair(3, 0),
                          std::make_pair(3, 10), std::make_pair(0, 10)));

  rectangles = {{.x_min = 0, .x_max = 10, .y_min = 10, .y_max = 20},
                {.x_min = 0, .x_max = 10, .y_min = 0, .y_max = 10}};
  shape = TraceBoundary({0, 20}, 0, rectangles,
                        NaiveBuildNeighboursGraph(rectangles));
  EXPECT_THAT(shape.touching_box_index, ElementsAre(0, 0, 1, 1, 1, 0));
  EXPECT_THAT(shape.step_points,
              ElementsAre(std::make_pair(0, 20), std::make_pair(10, 20),
                          std::make_pair(10, 10), std::make_pair(10, 0),
                          std::make_pair(0, 0), std::make_pair(0, 10)));

  rectangles = {{.x_min = 0, .x_max = 10, .y_min = 10, .y_max = 20},
                {.x_min = 0, .x_max = 15, .y_min = 0, .y_max = 10}};
  shape = TraceBoundary({0, 20}, 0, rectangles,
                        NaiveBuildNeighboursGraph(rectangles));
  EXPECT_THAT(shape.touching_box_index, ElementsAre(0, 0, 1, 1, 1, 1, 0));
  EXPECT_THAT(shape.step_points,
              ElementsAre(std::make_pair(0, 20), std::make_pair(10, 20),
                          std::make_pair(10, 10), std::make_pair(15, 10),
                          std::make_pair(15, 0), std::make_pair(0, 0),
                          std::make_pair(0, 10)));

  rectangles = {{.x_min = 0, .x_max = 10, .y_min = 10, .y_max = 20},
                {.x_min = 0, .x_max = 10, .y_min = 0, .y_max = 10},
                {.x_min = 10, .x_max = 20, .y_min = 0, .y_max = 10}};
  shape = TraceBoundary({0, 20}, 0, rectangles,
                        NaiveBuildNeighboursGraph(rectangles));
  EXPECT_THAT(shape.touching_box_index, ElementsAre(0, 0, 2, 2, 2, 1, 1, 0));
  EXPECT_THAT(shape.step_points,
              ElementsAre(std::make_pair(0, 20), std::make_pair(10, 20),
                          std::make_pair(10, 10), std::make_pair(20, 10),
                          std::make_pair(20, 0), std::make_pair(10, 0),
                          std::make_pair(0, 0), std::make_pair(0, 10)));
}

// Naive but long and inefficient implementation of GetPotentialPolygonCuts.
std::array<std::vector<PolygonCut>, 4> GetPotentialPolygonCutsNaive(
    FlatShape& shape) {
  std::array<std::vector<PolygonCut>, 4> cuts;

  int original_N = shape.points.size();
  if (original_N == 0) return cuts;

  // 1. Build a `prev` lookup array to easily access the previous vertex
  //    for any given vertex without an expensive linear search.
  std::vector<int> prev(original_N);
  for (int i = 0; i < original_N; ++i) {
    prev[shape.next[i]] = i;
  }

  // We only iterate up to `original_N`. Any points added during edge-splitting
  // are perfectly straight/collinear and cannot be concave vertices.
  for (int i = 0; i < original_N; ++i) {
    auto A = shape.points[prev[i]];
    auto B = shape.points[i];
    auto C = shape.points[shape.next[i]];

    // Vector u = A -> B, Vector v = B -> C
    IntegerValue ux = B.first - A.first;
    IntegerValue uy = B.second - A.second;
    IntegerValue vx = C.first - B.first;
    IntegerValue vy = C.second - B.second;

    // 2. Identify Concave Vertices
    // Cross product: ux*vy - uy*vx.
    // Given "solid on right", a strictly positive cross product means a left
    // turn, which corresponds to a 270-degree concave interior angle.
    IntegerValue cross_product = ux * vy - uy * vx;

    if (cross_product > 0) {
      std::vector<EdgePosition> inward_dirs;

      // 3. Determine the two inward shooting directions.
      // For a concave vertex, these are the forward continuations of A->B and
      // C->B. Continuation of A->B (same direction as u)
      if (ux > 0)
        inward_dirs.push_back(EdgePosition::RIGHT);
      else if (ux < 0)
        inward_dirs.push_back(EdgePosition::LEFT);
      else if (uy > 0)
        inward_dirs.push_back(EdgePosition::TOP);  // Assumes +Y is Up
      else if (uy < 0)
        inward_dirs.push_back(EdgePosition::BOTTOM);  // Assumes -Y is Down

      // Continuation of C->B (opposite direction of v)
      if (vx > 0)
        inward_dirs.push_back(EdgePosition::LEFT);
      else if (vx < 0)
        inward_dirs.push_back(EdgePosition::RIGHT);
      else if (vy > 0)
        inward_dirs.push_back(EdgePosition::BOTTOM);
      else if (vy < 0)
        inward_dirs.push_back(EdgePosition::TOP);

      // 4. Cast rays in both inward directions to find the closest opposite
      // edge
      for (EdgePosition dir : inward_dirs) {
        IntegerValue min_dist = std::numeric_limits<IntegerValue>::max();
        int best_edge = -1;
        std::pair<IntegerValue, IntegerValue> hit_point;

        // Re-evaluate size on every ray cast to include dynamically split
        // edges!
        int current_N = shape.points.size();

        for (int k = 0; k < current_N; ++k) {
          auto P1 = shape.points[k];
          auto P2 = shape.points[shape.next[k]];

          // Check for intersection with perpendicular edges ahead of the ray
          if (dir == EdgePosition::RIGHT) {
            if (P1.first == P2.first &&
                P1.first > B.first) {  // Vertical edge to the right
              if (std::min(P1.second, P2.second) <= B.second &&
                  B.second <= std::max(P1.second, P2.second)) {
                IntegerValue dist = P1.first - B.first;
                if (dist < min_dist) {
                  min_dist = dist;
                  best_edge = k;
                  hit_point = {P1.first, B.second};
                }
              }
            }
          } else if (dir == EdgePosition::LEFT) {
            if (P1.first == P2.first &&
                P1.first < B.first) {  // Vertical edge to the left
              if (std::min(P1.second, P2.second) <= B.second &&
                  B.second <= std::max(P1.second, P2.second)) {
                IntegerValue dist = B.first - P1.first;
                if (dist < min_dist) {
                  min_dist = dist;
                  best_edge = k;
                  hit_point = {P1.first, B.second};
                }
              }
            }
          } else if (dir == EdgePosition::TOP) {
            if (P1.second == P2.second &&
                P1.second > B.second) {  // Horizontal edge above
              if (std::min(P1.first, P2.first) <= B.first &&
                  B.first <= std::max(P1.first, P2.first)) {
                IntegerValue dist = P1.second - B.second;
                if (dist < min_dist) {
                  min_dist = dist;
                  best_edge = k;
                  hit_point = {B.first, P1.second};
                }
              }
            }
          } else if (dir == EdgePosition::BOTTOM) {
            if (P1.second == P2.second &&
                P1.second < B.second) {  // Horizontal edge below
              if (std::min(P1.first, P2.first) <= B.first &&
                  B.first <= std::max(P1.first, P2.first)) {
                IntegerValue dist = B.second - P1.second;
                if (dist < min_dist) {
                  min_dist = dist;
                  best_edge = k;
                  hit_point = {B.first, P1.second};
                }
              }
            }
          }
        }

        // 5. Apply the cut and split the edge if necessary
        if (best_edge != -1) {
          int end_idx = -1;
          auto P1 = shape.points[best_edge];
          auto P2 = shape.points[shape.next[best_edge]];

          if (hit_point == P1) {
            end_idx = best_edge;
          } else if (hit_point == P2) {
            end_idx = shape.next[best_edge];
          } else {
            // The cut landed in the middle of a segment. Split it!
            end_idx = shape.points.size();
            shape.points.push_back(hit_point);

            // Maintain the circular linked list geometry
            shape.next.push_back(shape.next[best_edge]);
            shape.next[best_edge] = end_idx;
          }

          PolygonCut cut;
          cut.start = B;
          cut.end = hit_point;
          cut.start_index = i;
          cut.end_index = end_idx;

          cuts[dir].push_back(cut);
        }
      }
    }
  }

  return cuts;
}

TEST(GetPotentialPolygonCutsTest, Random) {
  constexpr int kNumRuns = DEBUG_MODE ? 100 : 1000;
  absl::BitGen bit_gen;

  for (int run = 0; run < kNumRuns; ++run) {
    // Start by generating a feasible problem that we know the solution with
    // some items fixed.
    std::vector<Rectangle> input =
        GenerateNonConflictingRectanglesWithPacking({100, 100}, 60, bit_gen);
    std::shuffle(input.begin(), input.end(), bit_gen);
    const int num_fixed_rectangles = input.size() * 2 / 3;
    const absl::Span<const Rectangle> fixed_rectangles =
        absl::MakeConstSpan(input).subspan(0, num_fixed_rectangles);
    const absl::Span<const Rectangle> other_rectangles =
        absl::MakeSpan(input).subspan(num_fixed_rectangles);
    const std::vector<RectangleInRange> input_in_range =
        MakeItemsFromRectangles(other_rectangles, 0.6, bit_gen);

    std::vector<SingleShape> shapes = BoxesToShapes(fixed_rectangles);
    for (auto& shape : shapes) {
      FlatShape flat_shape = BuildFlatShape(shape);
      FlatShape flat_shape_naive = BuildFlatShape(shape);
      auto cuts = GetPotentialPolygonCuts(flat_shape);
      auto cuts_naive = GetPotentialPolygonCutsNaive(flat_shape_naive);
      for (auto* cut_sol_ptr : {&cuts, &cuts_naive}) {
        auto& cut_sol = *cut_sol_ptr;
        for (int i = 0; i < 4; ++i) {
          absl::c_sort(
              cut_sol[i], [](const PolygonCut& a, const PolygonCut& b) {
                return std::tie(a.start, a.end) < std::tie(b.start, b.end);
              });
        }
      }
      for (int i = 0; i < 4; ++i) {
        auto check = [&](bool condition, absl::string_view message) {
          if (!condition) {
            std::cerr << message << "\nOptimized:\n"
                      << RenderShapes(std::nullopt, fixed_rectangles, shapes,
                                      RenderCuts(cuts))
                      << "Naive:\n"
                      << RenderShapes(std::nullopt, fixed_rectangles, shapes,
                                      RenderCuts(cuts_naive));
            LOG(FATAL) << message;
          }
        };
        // 1. Both algorithms MUST find the exact same number of concave cuts
        check(cuts[i].size() == cuts_naive[i].size(),
              absl::StrCat("Mismatch in cut count for direction ", i));

        for (int k = 0; k < cuts[i].size(); ++k) {
          const auto& opt_cut = cuts[i][k];
          const auto& naive_cut = cuts_naive[i][k];

          // 2. Prevent segfaults by guaranteeing indices were correctly
          // assigned
          ASSERT_GE(opt_cut.start_index, 0);
          ASSERT_GE(opt_cut.end_index, 0);
          ASSERT_GE(naive_cut.start_index, 0);
          ASSERT_GE(naive_cut.end_index, 0);

          // 3. The physical coordinates of the rays must be strictly identical
          check(opt_cut.start == naive_cut.start,
                absl::StrCat("Ray start coordinate mismatch in direction ", i));
          check(opt_cut.end == naive_cut.end,
                absl::StrCat("Ray end coordinate mismatch in direction ", i));

          // 4. The Graph Topology check (The most important part!)
          // This proves that regardless of mutation order or array length,
          // the linked list graph points exactly to the expected geometric
          // coordinate.
          check(flat_shape.points[opt_cut.start_index] ==
                    flat_shape_naive.points[naive_cut.start_index],
                "Ray start index coordinate mismatch in direction");

          check(flat_shape.points[opt_cut.end_index] ==
                    flat_shape_naive.points[naive_cut.end_index],
                "Ray end index coordinate mismatch in direction");

          // 5. Internal struct consistency
          // Ensure the pointer actually leads to the recorded coordinate
          CHECK_EQ(flat_shape.points[opt_cut.start_index], opt_cut.start);
          CHECK_EQ(flat_shape.points[opt_cut.end_index], opt_cut.end);
        }
      }
    }
  }
}

TEST(ContourTest, ExampleFromPaper) {
  const std::vector<Rectangle> input = BuildFromAsciiArt(R"(
                        *******************              
                        *******************              
    **********          *******************              
    **********          *******************              
    ***************************************              
    ***************************************              
    ***************************************              
    ***************************************              
    ***********     **************     ****              
    ***********     **************     ****              
    ***********     *******    ***     ****              
    ***********     *******    ***     ****              
    ***********     **************     ****              
    ***********     **************     ****              
    ***********     **************     ****              
    ***************************************              
    ***************************************              
    ***************************************              
        **************************************           
        **************************************           
        **************************************           
        *******************************                  
        ***************************************          
        ***************************************          
        ****************    ****************             
        ****************    ****************             
        ******              ***                          
        ******              ***                          
        ******              ***                          
        ******                                           
    )");
  auto s = BoxesToShapes(input);
  LOG(INFO) << RenderDot(std::nullopt, input);
  const std::vector<Rectangle> output = CutShapeIntoRectangles(s[0]);
  LOG(INFO) << RenderDot(std::nullopt, output);
  EXPECT_THAT(output.size(), 16);
}

bool RectanglesCoverSameArea(absl::Span<const Rectangle> a,
                             absl::Span<const Rectangle> b) {
  return RegionIncludesOther(a, b) && RegionIncludesOther(b, a);
}

TEST(ReduceNumberOfBoxes, RandomTestNoOptional) {
  constexpr int kNumRuns = DEBUG_MODE ? 100 : 1000;
  absl::BitGen bit_gen;

  for (int run = 0; run < kNumRuns; ++run) {
    // Start by generating a feasible problem that we know the solution with
    // some items fixed.
    std::vector<Rectangle> input =
        GenerateNonConflictingRectanglesWithPacking({100, 100}, 60, bit_gen);
    std::shuffle(input.begin(), input.end(), bit_gen);

    std::vector<Rectangle> output = input;
    std::vector<Rectangle> optional_rectangles_empty;
    ReduceNumberOfBoxesExactMandatory(&output, &optional_rectangles_empty);
    if (run == 0) {
      LOG(INFO) << "Presolved:\n" << RenderDot(std::nullopt, input);
      LOG(INFO) << "To:\n" << RenderDot(std::nullopt, output);
    }

    if (output.size() > input.size()) {
      LOG(INFO) << "Presolved:\n" << RenderDot(std::nullopt, input);
      LOG(INFO) << "To:\n" << RenderDot(std::nullopt, output);
      ADD_FAILURE() << "ReduceNumberofBoxes() increased the number of boxes, "
                       "but it should be optimal in reducing them!";
    }
    CHECK(RectanglesCoverSameArea(output, input));
  }
}

TEST(ReduceNumberOfBoxes, Problematic) {
  // This example shows that we must consider diagonals that touch only on their
  // extremities as "intersecting" for the bipartite graph.
  const std::vector<Rectangle> input = {
      {.x_min = 26, .x_max = 51, .y_min = 54, .y_max = 81},
      {.x_min = 51, .x_max = 78, .y_min = 44, .y_max = 67},
      {.x_min = 51, .x_max = 62, .y_min = 67, .y_max = 92},
      {.x_min = 78, .x_max = 98, .y_min = 24, .y_max = 54},
  };
  std::vector<Rectangle> output = input;
  std::vector<Rectangle> optional_rectangles_empty;
  ReduceNumberOfBoxesExactMandatory(&output, &optional_rectangles_empty);
  LOG(INFO) << "Presolved:\n" << RenderDot(std::nullopt, input);
  LOG(INFO) << "To:\n" << RenderDot(std::nullopt, output);
}

// This example shows that sometimes the best solution with respect to minimum
// number of boxes requires *not* filling a hole. Actually this follows from the
// formula that the minimum number of rectangles in a partition of a polygon
// with n vertices and h holes is n/2 + h − g − 1, where g is the number of
// non-intersecting good diagonals. This test-case shows a polygon with 4
// internal vertices, 1 hole and 4 non-intersecting good diagonals that include
// the hole. Removing the hole reduces the n/2 term by 2, decreases the h term
// by 1, but decreases the g term by 4.
//
//          ***********************
//          ***********************
//          ***********************.....................
//          ***********************.....................
//          ***********************.....................
//          ***********************.....................
//          ***********************.....................
// ++++++++++++++++++++++          .....................
// ++++++++++++++++++++++          .....................
// ++++++++++++++++++++++          .....................
// ++++++++++++++++++++++000000000000000000000000
// ++++++++++++++++++++++000000000000000000000000
// ++++++++++++++++++++++000000000000000000000000
//                       000000000000000000000000
//                       000000000000000000000000
//                       000000000000000000000000
//                       000000000000000000000000
//
TEST(ReduceNumberOfBoxes, Problematic2) {
  const std::vector<Rectangle> input = {
      {.x_min = 64, .x_max = 82, .y_min = 76, .y_max = 98},
      {.x_min = 39, .x_max = 59, .y_min = 63, .y_max = 82},
      {.x_min = 59, .x_max = 78, .y_min = 61, .y_max = 76},
      {.x_min = 44, .x_max = 64, .y_min = 82, .y_max = 100},
  };
  std::vector<Rectangle> output = input;
  std::vector<Rectangle> optional_rectangles = {
      {.x_min = 59, .x_max = 64, .y_min = 76, .y_max = 82},
  };
  ReduceNumberOfBoxesExactMandatory(&output, &optional_rectangles);
  LOG(INFO) << "Presolving:\n" << RenderDot(std::nullopt, input);

  // Presolve will refuse to do anything since removing the hole will increase
  // the number of boxes.
  CHECK(input == output);
}

TEST(DetectDisjointRegionIn2dPackingTest, Basic) {
  // Note that the hole of size 1 is ignored since no box is small enough to
  // fit in it.
  const std::vector<Rectangle> fixed_rectangles = BuildFromAsciiArt(R"(
#######################################
#######################################
#######################################
###########     ##############     ####
###########     ##############     ####
###########     #######    ###     ####
###########     #######    ###     ####
###########     ##############     ####
###########     ##############     ####
###########     #######################
#######################################
#######################################
###################### ################
#######################################)");

  Rectangle bb = fixed_rectangles[0];
  for (const Rectangle& r : fixed_rectangles) {
    bb.GrowToInclude(r);
  }
  const std::vector<RectangleInRange> non_fixed_rectangles = {
      {.box_index = 0, .bounding_area = bb, .x_size = 2, .y_size = 2},
  };

  auto res = DetectDisjointRegionIn2dPacking(non_fixed_rectangles,
                                             fixed_rectangles, 100);
  EXPECT_THAT(res.bins.size(), 3);
  std::sort(res.bins.begin(), res.bins.end(),
            [](const Disjoint2dPackingResult::Bin& a,
               const Disjoint2dPackingResult::Bin& b) {
              return a.bin_area[0].SizeY() < b.bin_area[0].SizeY();
            });
  EXPECT_TRUE(
      RectanglesCoverSameArea(res.bins[0].fixed_boxes, BuildFromAsciiArt(R"(
#######################################
#######################################
#######################################
#######################################
#######################################
#######################    ############
#######################    ############
#######################################
#######################################
#######################################
#######################################
#######################################
#######################################
#######################################)")));

  EXPECT_TRUE(
      RectanglesCoverSameArea(res.bins[1].fixed_boxes, BuildFromAsciiArt(R"(
#######################################
#######################################
#######################################
##############################     ####
##############################     ####
##############################     ####
##############################     ####
##############################     ####
##############################     ####
#######################################
#######################################
#######################################
#######################################
#######################################)")));

  EXPECT_TRUE(
      RectanglesCoverSameArea(res.bins[2].fixed_boxes, BuildFromAsciiArt(R"(
#######################################
#######################################
#######################################
###########     #######################
###########     #######################
###########     #######################
###########     #######################
###########     #######################
###########     #######################
###########     #######################
#######################################
#######################################
#######################################
#######################################)")));
}

TEST(BoxesToShapesTest, Empty) { EXPECT_THAT(BoxesToShapes({}), IsEmpty()); }

TEST(BoxesToShapesTest, InteriorPlusAndTJunctions) {
  // Four rectangles meeting at an interior '+'-junction form one rectangle.
  const std::vector<Rectangle> plus_grid = {
      {.x_min = 0, .x_max = 5, .y_min = 0, .y_max = 5},
      {.x_min = 5, .x_max = 10, .y_min = 0, .y_max = 5},
      {.x_min = 0, .x_max = 5, .y_min = 5, .y_max = 10},
      {.x_min = 5, .x_max = 10, .y_min = 5, .y_max = 10},
  };
  const std::vector<SingleShape> plus_shapes = BoxesToShapes(plus_grid);
  ASSERT_EQ(plus_shapes.size(), 1);
  EXPECT_THAT(plus_shapes[0].holes, IsEmpty());
  EXPECT_THAT(plus_shapes[0].boundary.step_points,
              ElementsAre(std::make_pair(0, 0), std::make_pair(0, 10),
                          std::make_pair(10, 10), std::make_pair(10, 0)));

  // Three rectangles meeting at an interior 'T'-junction also form one
  // rectangle (only 3 rectangles share (5, 10), yet it is purely interior).
  const std::vector<Rectangle> t_interior = {
      {.x_min = 0, .x_max = 10, .y_min = 10, .y_max = 20},
      {.x_min = 0, .x_max = 5, .y_min = 0, .y_max = 10},
      {.x_min = 5, .x_max = 10, .y_min = 0, .y_max = 10},
  };
  const std::vector<SingleShape> t_shapes = BoxesToShapes(t_interior);
  ASSERT_EQ(t_shapes.size(), 1);
  EXPECT_THAT(t_shapes[0].holes, IsEmpty());
  EXPECT_THAT(t_shapes[0].boundary.step_points,
              ElementsAre(std::make_pair(0, 0), std::make_pair(0, 20),
                          std::make_pair(10, 20), std::make_pair(10, 0)));

  // Three rectangles meeting at a concave L-corner keep (5, 10) on the
  // boundary.
  const std::vector<Rectangle> l_concave = {
      {.x_min = 0, .x_max = 5, .y_min = 10, .y_max = 20},
      {.x_min = 5, .x_max = 10, .y_min = 10, .y_max = 20},
      {.x_min = 5, .x_max = 10, .y_min = 0, .y_max = 10},
  };
  const std::vector<SingleShape> l_shapes = BoxesToShapes(l_concave);
  ASSERT_EQ(l_shapes.size(), 1);
  EXPECT_THAT(l_shapes[0].holes, IsEmpty());
  EXPECT_THAT(l_shapes[0].boundary.step_points,
              ElementsAre(std::make_pair(0, 10), std::make_pair(0, 20),
                          std::make_pair(10, 20), std::make_pair(10, 0),
                          std::make_pair(5, 0), std::make_pair(5, 10)));
}

TEST(BoxesToShapesTest, DiagonalPinchPoints) {
  // Two disconnected boxes touching diagonally (SW | NE) stay two shapes.
  const std::vector<Rectangle> sw_ne = {
      {.x_min = 0, .x_max = 10, .y_min = 0, .y_max = 10},
      {.x_min = 10, .x_max = 20, .y_min = 10, .y_max = 20},
  };
  const std::vector<SingleShape> sw_ne_shapes = BoxesToShapes(sw_ne);
  ASSERT_EQ(sw_ne_shapes.size(), 2);
  EXPECT_THAT(sw_ne_shapes[0].boundary.step_points,
              ElementsAre(std::make_pair(0, 0), std::make_pair(0, 10),
                          std::make_pair(10, 10), std::make_pair(10, 0)));
  EXPECT_THAT(sw_ne_shapes[1].boundary.step_points,
              ElementsAre(std::make_pair(10, 10), std::make_pair(10, 20),
                          std::make_pair(20, 20), std::make_pair(20, 10)));

  // Two disconnected boxes touching diagonally (NW | SE) stay two shapes.
  const std::vector<Rectangle> nw_se = {
      {.x_min = 0, .x_max = 10, .y_min = 10, .y_max = 20},
      {.x_min = 10, .x_max = 20, .y_min = 0, .y_max = 10},
  };
  const std::vector<SingleShape> nw_se_shapes = BoxesToShapes(nw_se);
  ASSERT_EQ(nw_se_shapes.size(), 2);
  EXPECT_THAT(nw_se_shapes[0].boundary.step_points,
              ElementsAre(std::make_pair(0, 10), std::make_pair(0, 20),
                          std::make_pair(10, 20), std::make_pair(10, 10)));
  EXPECT_THAT(nw_se_shapes[1].boundary.step_points,
              ElementsAre(std::make_pair(10, 0), std::make_pair(10, 10),
                          std::make_pair(20, 10), std::make_pair(20, 0)));

  // Same-component diagonal pinch around a void merges cleanly into one loop.
  const std::vector<Rectangle> pinched_loop = {
      {.x_min = 0, .x_max = 10, .y_min = 0, .y_max = 10},
      {.x_min = 10, .x_max = 20, .y_min = 10, .y_max = 20},
      {.x_min = -10, .x_max = 0, .y_min = 0, .y_max = 30},
      {.x_min = 0, .x_max = 20, .y_min = 20, .y_max = 30},
  };
  const std::vector<SingleShape> pinched_shapes = BoxesToShapes(pinched_loop);
  ASSERT_EQ(pinched_shapes.size(), 1);
  EXPECT_THAT(pinched_shapes[0].holes, IsEmpty());
  EXPECT_TRUE(RectanglesCoverSameArea(CutShapeIntoRectangles(pinched_shapes[0]),
                                      pinched_loop));
}

TEST(BoxesToShapesTest, NestedIslandsAndStackedHoles) {
  // Outer frame [0, 100] x [0, 100] with:
  // - a big hole [10, 90] x [10, 80] containing an island [20, 80] x [20, 70]
  //   that itself has a hole [30, 70] x [30, 60];
  // - a second hole [10, 90] x [85, 95] stacked directly above the first hole
  //   at the exact same min_x = 10.
  const std::vector<Rectangle> input = {
      // Outer frame around the two stacked holes.
      {.x_min = 0, .x_max = 10, .y_min = 0, .y_max = 100},
      {.x_min = 90, .x_max = 100, .y_min = 0, .y_max = 100},
      {.x_min = 10, .x_max = 90, .y_min = 0, .y_max = 10},
      {.x_min = 10, .x_max = 90, .y_min = 80, .y_max = 85},
      {.x_min = 10, .x_max = 90, .y_min = 95, .y_max = 100},
      // Island inside the lower hole, with its own interior hole.
      {.x_min = 20, .x_max = 30, .y_min = 20, .y_max = 70},
      {.x_min = 70, .x_max = 80, .y_min = 20, .y_max = 70},
      {.x_min = 30, .x_max = 70, .y_min = 20, .y_max = 30},
      {.x_min = 30, .x_max = 70, .y_min = 60, .y_max = 70},
  };
  const std::vector<SingleShape> shapes = BoxesToShapes(input);
  ASSERT_EQ(shapes.size(), 2);
  // Outer frame has 2 holes; inner island has 1 hole.
  EXPECT_EQ(shapes[0].holes.size(), 2);
  EXPECT_EQ(shapes[1].holes.size(), 1);

  std::vector<Rectangle> reconstructed;
  for (const SingleShape& shape : shapes) {
    const std::vector<Rectangle> cut = CutShapeIntoRectangles(shape);
    reconstructed.insert(reconstructed.end(), cut.begin(), cut.end());
  }
  EXPECT_TRUE(RectanglesCoverSameArea(reconstructed, input));
}

TEST(BoxesToShapesTest, IslandPinchingHoleWallAndLargeCoords) {
  constexpr IntegerValue kBase = 1'000'000'000'000;
  // Frame with an inward shelf in the hole, plus an island touching the shelf
  // at a diagonal pinch-point, shifted by 10^12.
  const std::vector<Rectangle> input = {
      {.x_min = kBase + 0,
       .x_max = kBase + 10,
       .y_min = kBase + 0,
       .y_max = kBase + 60},
      {.x_min = kBase + 90,
       .x_max = kBase + 100,
       .y_min = kBase + 0,
       .y_max = kBase + 60},
      {.x_min = kBase + 10,
       .x_max = kBase + 90,
       .y_min = kBase + 0,
       .y_max = kBase + 10},
      {.x_min = kBase + 10,
       .x_max = kBase + 90,
       .y_min = kBase + 50,
       .y_max = kBase + 60},
      // Shelf inside hole: [10, 30] x [10, 20].
      {.x_min = kBase + 10,
       .x_max = kBase + 30,
       .y_min = kBase + 10,
       .y_max = kBase + 20},
      // Island touching shelf diagonally at (30, 20): [30, 70] x [20, 40].
      {.x_min = kBase + 30,
       .x_max = kBase + 70,
       .y_min = kBase + 20,
       .y_max = kBase + 40},
  };
  const std::vector<SingleShape> shapes = BoxesToShapes(input);
  ASSERT_EQ(shapes.size(), 2);
  EXPECT_EQ(shapes[0].holes.size(), 1);
  EXPECT_THAT(shapes[1].holes, IsEmpty());

  std::vector<Rectangle> reconstructed;
  for (const SingleShape& shape : shapes) {
    const std::vector<Rectangle> cut = CutShapeIntoRectangles(shape);
    reconstructed.insert(reconstructed.end(), cut.begin(), cut.end());
  }
  EXPECT_TRUE(RectanglesCoverSameArea(reconstructed, input));
}

TEST(BoxesToShapesTest, RandomGridStressTest) {
  // Dense random binary grids exercise '+', 'T', diagonal pinch-points,
  // pinched holes, and nested islands inside holes far more frequently than
  // random box packings.
  absl::BitGen bit_gen;
  constexpr int kGridSize = 10;
  constexpr int kNumRuns = DEBUG_MODE ? 60 : 200;

  for (int run = 0; run < kNumRuns; ++run) {
    const double density = (run % 3 == 0) ? 0.35 : (run % 3 == 1 ? 0.5 : 0.65);
    std::vector<Rectangle> rects;
    for (int x = 0; x < kGridSize; ++x) {
      for (int y = 0; y < kGridSize; ++y) {
        if (absl::Bernoulli(bit_gen, density)) {
          rects.push_back(
              {.x_min = x, .x_max = x + 1, .y_min = y, .y_max = y + 1});
        }
      }
    }
    if (run % 2 == 1) {
      std::vector<Rectangle> empty;
      ReduceNumberofBoxesGreedy(&rects, &empty);
    }
    std::shuffle(rects.begin(), rects.end(), bit_gen);

    const Neighbours neighbours = NaiveBuildNeighboursGraph(rects);
    const std::vector<std::vector<int>> components =
        SplitInConnectedComponents(rects);
    const std::vector<SingleShape> shapes = BoxesToShapes(rects);
    ASSERT_EQ(shapes.size(), components.size());

    std::vector<Rectangle> reconstructed;
    for (const SingleShape& shape : shapes) {
      const auto check_path = [&](const ShapePath& path) {
        ASSERT_GE(path.step_points.size(), 4);
        const int start_box = FindStartingBoxForMinVertexSegment(
            path.step_points[0], path.step_points[1], rects);
        const NaiveShapePath expected_raw =
            TraceBoundary(path.step_points[0], start_box, rects, neighbours);
        EXPECT_EQ(path.step_points,
                  SimplifyCollinearPoints(expected_raw.step_points));
      };
      check_path(shape.boundary);
      for (const ShapePath& hole : shape.holes) {
        check_path(hole);
      }
      const std::vector<Rectangle> cut = CutShapeIntoRectangles(shape);
      reconstructed.insert(reconstructed.end(), cut.begin(), cut.end());
    }
    EXPECT_TRUE(RectanglesCoverSameArea(reconstructed, rects));
  }
}

TEST(ReduceNumberofBoxesGreedyTest, ReverseChainAndSpiralLargeN) {
  // Reverse-ordered row of 5,000 adjacent boxes would take O(N^2) with a naive
  // multi-pass loop; single-pass merging handles it in O(N).
  constexpr int kChainLength = 5000;
  std::vector<Rectangle> mandatory;
  mandatory.reserve(kChainLength);
  for (int i = kChainLength - 1; i >= 0; --i) {
    mandatory.push_back({.x_min = i, .x_max = i + 1, .y_min = 0, .y_max = 1});
  }
  std::vector<Rectangle> optional;
  EXPECT_EQ(ReduceNumberofBoxesGreedy(&mandatory, &optional), kModified);
  EXPECT_THAT(mandatory,
              ElementsAre(Rectangle{
                  .x_min = 0, .x_max = kChainLength, .y_min = 0, .y_max = 1}));

  // 2D spiral stored from outside in: each merge unlocks only the next outer
  // rectangle along the alternating axis.
  constexpr int kLayers = 500;
  std::vector<Rectangle> spiral;
  spiral.reserve(4 * kLayers + 1);
  for (int k = kLayers; k >= 1; --k) {
    // Top bar, left bar, bottom bar, right bar wrapping [-k+1, k]^2.
    spiral.push_back({.x_min = -k, .x_max = k + 1, .y_min = k, .y_max = k + 1});
    spiral.push_back({.x_min = -k, .x_max = -k + 1, .y_min = -k, .y_max = k});
    spiral.push_back(
        {.x_min = -k + 1, .x_max = k + 1, .y_min = -k, .y_max = -k + 1});
    spiral.push_back({.x_min = k, .x_max = k + 1, .y_min = -k + 1, .y_max = k});
  }
  spiral.push_back({.x_min = 0, .x_max = 1, .y_min = 0, .y_max = 1});
  EXPECT_EQ(ReduceNumberofBoxesGreedy(&spiral, &optional), kModified);
  EXPECT_THAT(spiral, ElementsAre(Rectangle{.x_min = -kLayers,
                                            .x_max = kLayers + 1,
                                            .y_min = -kLayers,
                                            .y_max = kLayers + 1}));
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
