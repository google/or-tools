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

#ifndef ORTOOLS_PACKING_BINPACKING_2D_PARSER_H_
#define ORTOOLS_PACKING_BINPACKING_2D_PARSER_H_

#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "ortools/packing/multiple_dimensions_bin_packing.pb.h"

namespace operations_research {
namespace packing {

// A BinPacking parser.
// It supports the following file format:
//  - 2bp:
//    see http://or.dei.unibo.it/library/two-dimensional-bin-packing-problem
//  - Binpacking with conflicts:
//    see http://or.dei.unibo.it/library/bin-packing-problem-conflicts
//
// The generated problems have the following characteristics:
//
// You have one box with n dimensions. The size of the box is stored in the
// field box_shape().
// You need to fit items into this box. Each item has the same number of
// dimensions and one or more possible shapes (this usually means that
// you can rotate the item). Each item has a value, and a possible list of
// conflicts (items you cannot put alongside this item).
// The objective of the problem is to fit as many items as possible in the box
// while maximizing the sum of values of selected items. For each item, you need
// to select the shape and the position of the item in the box.
// Each item must not overlap (in n dimensions) with any other item.
class BinPacking2dParser {
 public:
  // Loads the 'instance'th instance of the bin packing problem in the given
  // file. The instances are 1-based (first is 1).
  static absl::StatusOr<MultipleDimensionsBinPackingProblem> Load2BPFile(
      absl::string_view file_name, int instance);

 private:
  enum LoadStatus { NOT_STARTED = 0, INSTANCE_FOUND = 1, PARSING_FINISHED = 2 };

  BinPacking2dParser() = default;

  void ProcessNew2BpLine(absl::string_view line, int instance);

  MultipleDimensionsBinPackingProblem problem_;
  LoadStatus load_status_ = NOT_STARTED;
  int num_items_ = 0;
  int instances_seen_ = 0;
};

}  // namespace packing
}  // namespace operations_research

#endif  // ORTOOLS_PACKING_BINPACKING_2D_PARSER_H_
