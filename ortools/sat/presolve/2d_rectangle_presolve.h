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

#ifndef ORTOOLS_SAT_PRESOLVE_2D_RECTANGLE_PRESOLVE_H_
#define ORTOOLS_SAT_PRESOLVE_2D_RECTANGLE_PRESOLVE_H_

#include <array>
#include <utility>
#include <vector>

#include "absl/types/span.h"
#include "ortools/sat/diffn_util.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/sat_status.h"

namespace operations_research {
namespace sat {

// Given a set of fixed boxes and a set of boxes that are not yet
// fixed (but attributed a range), look for a more optimal set of fixed
// boxes that are equivalent to the initial set of fixed boxes. This
// uses "equivalent" in the sense that a placement of the non-fixed boxes will
// be non-overlapping with all other boxes if and only if it was with the
// original set of fixed boxes too.
ModificationStatus PresolveFixed2dRectangles(
    absl::Span<const RectangleInRange> non_fixed_boxes,
    std::vector<Rectangle>* fixed_boxes);

// Detect whether the fixed boxes of a no_overlap_2d constraint are splitting
// the space into separate components and thus can be replaced by one
// no_overlap_2d constraint per component. If this is not possible, return an
// empty result. Otherwise, return a struct containing what boxes (fixed and
// non-fixed) are needed in each new constraint.
//
// Note that for this to be correct, we need to introduce new boxes to "fill"
// the space occupied by the other components. For example, if we have a
// no_overlap_2d constraint with the fixed boxes and the bounding box of the
// non-fixed boxes as follows:
// +---------------------+
// |                     |
// |                     |
// |                     |
// |                     |
// |                     |
// |   ++++++++++++++++++|
// |   ++++++++++++++++++|
// |   ++++++++++++++++++|
// |*****                |
// |*****                |
// |*****                |
// |                     |
// |                     |
// |                     |
// +---------------------+
// and we are building the new no_overlap_2d constraint for the space below, we
// would need to add two new fixed boxes (the '.' and the 'o' one):
// +---------------------+
// |ooooooooooooooooooooo|
// |ooooooooooooooooooooo|
// |ooooooooooooooooooooo|
// |ooooooooooooooooooooo|
// |ooooooooooooooooooooo|
// |...++++++++++++++++++|
// |...++++++++++++++++++|
// |...++++++++++++++++++|
// |*****                |
// |*****                |
// |*****                |
// |                     |
// |                     |
// |                     |
// +---------------------+
// This ensures that the new no_overlap_2d constraint will impose the box to be
// in that component as it should. Note that in the example above, the number of
// boxes won't really increase after a presolve pass, since the presolve for
// fixed boxes will simplify it to two fixed boxes again.
struct Disjoint2dPackingResult {
  struct Bin {
    // Fixed boxes that the non-fixed boxes in this bin cannot overlap with.
    std::vector<Rectangle> fixed_boxes;
    // Non-fixed boxes on the original problem to copy to this new constraint.
    std::vector<int> non_fixed_box_indexes;
    // Area that is covered by the connected component the bin represents,
    // encoded as a non-overlapping set of rectangles.
    std::vector<Rectangle> bin_area;
  };
  std::vector<Bin> bins;
};
Disjoint2dPackingResult DetectDisjointRegionIn2dPacking(
    absl::Span<const RectangleInRange> non_fixed_boxes,
    absl::Span<const Rectangle> fixed_boxes, int max_num_components);

// Given two vectors of non-overlapping rectangles defining two regions of the
// space: one mandatory region that must be occupied and one optional region
// that can be occupied, try to build a vector of as few non-overlapping
// rectangles as possible defining a region R that satisfies:
//   - R \subset (mandatory \union optional);
//   - mandatory \subset R.
//
// The function updates the vector of `mandatory_rectangles` with `R` and
// `optional_rectangles` with `optional_rectangles \setdiff R`. It returns
// `kModified` if `mandatory_rectangles` was updated.
//
// This function uses a greedy algorithm that merges rectangles that share an
// edge.
ModificationStatus ReduceNumberofBoxesGreedy(
    std::vector<Rectangle>* mandatory_rectangles,
    std::vector<Rectangle>* optional_rectangles);

// Same as above, but this implementation returns the optimal solution in
// minimizing the number of boxes if `optional_rectangles` is empty. On the
// other hand, its handling of optional boxes is rather limited. It simply fills
// the holes in the mandatory boxes with optional boxes, if possible.
ModificationStatus ReduceNumberOfBoxesExactMandatory(
    std::vector<Rectangle>* mandatory_rectangles,
    std::vector<Rectangle>* optional_rectangles);

enum EdgePosition { TOP = 0, RIGHT = 1, BOTTOM = 2, LEFT = 3 };

template <typename Sink>
void AbslStringify(Sink& sink, EdgePosition e) {
  switch (e) {
    case EdgePosition::TOP:
      sink.Append("TOP");
      break;
    case EdgePosition::RIGHT:
      sink.Append("RIGHT");
      break;
    case EdgePosition::BOTTOM:
      sink.Append("BOTTOM");
      break;
    case EdgePosition::LEFT:
      sink.Append("LEFT");
      break;
  }
}

// Given a set of non-overlapping rectangles, splits their indices into
// connected components, where two rectangles are adjacent if their edges share
// a segment of non-zero length. In particular, rectangles touching only at a
// corner are not considered adjacent:
//
// ********
// ********
// ********
// ********
//         +++++++++
//         +++++++++
//         +++++++++
//         +++++++++
//
// Precondition: All rectangles must be disjoint and have positive area.
std::vector<std::vector<int>> SplitInConnectedComponents(
    absl::Span<const Rectangle> rectangles);

// Represents a closed cyclic orthogonal contour loop. The last point
// conceptually connects back to the first point, and consecutive edges
// alternate between horizontal and vertical segments.
struct ShapePath {
  std::vector<std::pair<IntegerValue, IntegerValue>> step_points;
};

// Represents a single contiguous orthogonal shape (a connected component of
// rectangles) defined by its outer envelope and any internal voids.
//
// Topological orientation ("solid on right"):
// - `boundary`: The exterior envelope, traced in clockwise order.
// - `holes`: The internal voids, naturally traced in counter-clockwise
//   order to maintain the interior solid mass on the right side of the path.
struct SingleShape {
  ShapePath boundary;
  std::vector<ShapePath> holes;
};

// Given a set of non-overlapping rectangles, splits them into connected
// components (with two rectangles being connected if they share a side of
// non-zero length) and converts each component into a single shape with an
// exterior boundary and zero or more holes.
//
// Note that if two rectangles touch only at a single diagonal point, there are
// two possible ways to continue the contour. We make the choice of continuing
// on the same rectangle it was touching before the pinch-point.
std::vector<SingleShape> BoxesToShapes(absl::Span<const Rectangle> rectangles);

// Given a single shape, returns a set of non-overlapping rectangles that
// is a paving of the shape. This function always returns the minimum possible
// number of rectangles that can exactly pave the shape.
std::vector<Rectangle> CutShapeIntoRectangles(const SingleShape& shapes);

struct PolygonCut {
  std::pair<IntegerValue, IntegerValue> start;
  std::pair<IntegerValue, IntegerValue> end;
  int start_index;
  int end_index;
};

// A different representation of a shape. The two vectors must have the same
// size. The first one contains the points of the shape and the second one
// contains the index of the next point in the shape.
//
// Note that the code in this file is only correct for shapes with points
// connected only by horizontal or vertical lines.
struct FlatShape {
  std::vector<std::pair<IntegerValue, IntegerValue>> points;
  std::vector<int> next;
};

// Exposed for testing, documented in the .cc file.
FlatShape BuildFlatShape(const SingleShape& shape);
std::array<std::vector<PolygonCut>, 4> GetPotentialPolygonCuts(
    FlatShape& shape);

}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_PRESOLVE_2D_RECTANGLE_PRESOLVE_H_
