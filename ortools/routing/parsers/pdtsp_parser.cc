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

#include "ortools/routing/parsers/pdtsp_parser.h"

#include <cmath>
#include <cstdint>
#include <functional>
#include <vector>

#include "absl/log/check.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_split.h"
#include "absl/strings/string_view.h"
#include "ortools/base/mathutil.h"
#include "ortools/util/line_reader.h"

namespace operations_research::routing {
namespace {

int64_t ParseInt(absl::string_view word) {
  int64_t value;
  CHECK(absl::SimpleAtoi(word, &value));
  return value;
}

}  // namespace

absl::StatusOr<PdTspParser> PdTspParser::LoadFile(absl::string_view file_name) {
  PdTspParser parser;
  Sections section = SIZE_SECTION;
  ABSL_RETURN_IF_ERROR(ForEachLine(file_name, [&](absl::string_view line) {
    parser.ProcessNewLine(line, section);
  }));
  return parser;
}

std::function<int64_t(int, int)> PdTspParser::Distances() const {
  std::function<int64_t(int, int)> distances = [this](int from, int to) {
    const double xd = x_[from] - x_[to];
    const double yd = y_[from] - y_[to];
    const double d = sqrt(xd * xd + yd * yd);
    return MathUtil::FastInt64Round(d);
  };
  return distances;
}

void PdTspParser::ProcessNewLine(absl::string_view line, Sections& section) {
  const std::vector<absl::string_view> words =
      absl::StrSplit(line, absl::ByAnyChar(" :\t\r"), absl::SkipEmpty());
  if (!words.empty()) {
    switch (section) {
      case SIZE_SECTION: {
        const int size = ParseInt(words[0]);
        x_.resize(size, 0);
        y_.resize(size, 0);
        deliveries_.resize(size, -1);
        section = DEPOT_SECTION;
        break;
      }
      case DEPOT_SECTION:
        CHECK_GE(words.size(), 3);
        depot_ = ParseInt(words[0]) - 1;
        CHECK_GE(depot_, 0);
        CHECK_LT(depot_, x_.size());
        x_[depot_] = ParseInt(words[1]);
        y_[depot_] = ParseInt(words[2]);
        deliveries_[depot_] = -1;
        section = NODE_SECTION;
        break;
      case NODE_SECTION: {
        const int kEof = -999;
        const int id = ParseInt(words[0]) - 1;
        if (id + 1 == kEof) {
          section = EOF_SECTION;
        } else {
          CHECK_GE(words.size(), 4);
          CHECK_GE(id, 0);
          CHECK_LT(id, x_.size());
          x_[id] = ParseInt(words[1]);
          y_[id] = ParseInt(words[2]);
          const bool is_pickup = ParseInt(words[3]) == 0;
          if (is_pickup) {
            CHECK_GE(words.size(), 5);
            deliveries_[id] = ParseInt(words[4]) - 1;
          }
        }
        break;
      }
      case EOF_SECTION:
        break;
      default:
        break;
    }
  }
}

}  // namespace operations_research::routing
