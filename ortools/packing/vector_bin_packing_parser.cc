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

#include "ortools/packing/vector_bin_packing_parser.h"

#include <cstdint>
#include <utility>
#include <vector>

#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "absl/strings/string_view.h"
#include "ortools/packing/vector_bin_packing.pb.h"
#include "ortools/util/line_reader.h"

namespace operations_research {
namespace packing {
namespace vbp {

absl::StatusOr<VectorBinPackingProblem> VbpParser::ParseFile(
    absl::string_view data_filename) {
  VbpParser parser;
  parser.load_status_ = DIMENSION_SECTION;
  ABSL_RETURN_IF_ERROR(ForEachLine(data_filename, [&](absl::string_view line) {
    parser.ProcessLine(line);
    return parser.load_status_ == ERROR_FOUND ? LineReader::kStop
                                              : LineReader::kContinue;
  }));

  // Checks status.
  if (parser.load_status_ == ERROR_FOUND) {
    LOG(INFO) << parser.vbp_;
    return absl::InvalidArgumentError(
        absl::StrCat("Error parsing '", data_filename, "'"));
  }
  if (parser.vbp_.item_size() != parser.num_declared_items_) {
    return absl::InvalidArgumentError(absl::StrCat(
        "Item count mismatch in '", data_filename, "': expected ",
        parser.num_declared_items_, ", got ", parser.vbp_.item_size()));
  }
  return std::move(parser.vbp_);
}

void VbpParser::ReportError(absl::string_view line) {
  LOG(ERROR) << "Error: status = " << load_status_ << ", line = " << line;
  load_status_ = ERROR_FOUND;
}

void VbpParser::ProcessLine(absl::string_view line) {
  const std::vector<absl::string_view> words =
      absl::StrSplit(line, absl::ByAnyChar(" :\t\r"), absl::SkipEmpty());

  if (words.empty()) return;

  switch (load_status_) {
    case NOT_STARTED: {
      LOG(FATAL) << "Should not be here";
    }
    case DIMENSION_SECTION: {
      if (words.size() != 1) {
        ReportError(line);
        return;
      }
      num_resources_ = strtoint32(words[0]);
      load_status_ = BIN_SECTION;
      break;
    }
    case BIN_SECTION: {
      if (words.size() != num_resources_) {
        ReportError(line);
        return;
      }
      for (const absl::string_view dim_str : words) {
        vbp_.add_resource_capacity(strtoint64(dim_str));
      }
      load_status_ = NUMBER_OF_ITEMS_SECTION;
      break;
    }
    case NUMBER_OF_ITEMS_SECTION: {
      if (words.size() != 1) {
        ReportError(line);
        return;
      }
      num_declared_items_ = strtoint32(words[0]);
      load_status_ = ITEM_SECTION;
      break;
    }
    case ITEM_SECTION: {
      if (words.size() != num_resources_ + 1) {
        ReportError(line);
        return;
      }
      Item* const item = vbp_.add_item();
      for (int i = 0; i < num_resources_; ++i) {
        item->add_resource_usage(strtoint64(words[i]));
      }
      item->set_num_copies(strtoint32(words[num_resources_]));
      item->set_max_number_of_copies_per_bin(item->num_copies());
      break;
    }
    case ERROR_FOUND: {
      break;
    }
  }
}

int VbpParser::strtoint32(absl::string_view word) {
  int result;
  CHECK(absl::SimpleAtoi(word, &result));
  return result;
}

int64_t VbpParser::strtoint64(absl::string_view word) {
  int64_t result;
  CHECK(absl::SimpleAtoi(word, &result));
  return result;
}

}  // namespace vbp
}  // namespace packing
}  // namespace operations_research
