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

#ifndef ORTOOLS_UTIL_LINE_READER_H_
#define ORTOOLS_UTIL_LINE_READER_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>

#include "absl/base/attributes.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"

namespace operations_research {

// Streaming line reader for plain or compressed text files (e.g., .gz, .bz2)
// and in-memory strings.
//
// Line semantics:
// Yields the captured text of successive matches of
// `([^\n]*?)\r?\n|([^\n]+)$`. Concretely:
// - LF ("\n") and CRLF ("\r\n") terminators are stripped; standalone '\r'
//   characters (including at EOF) are preserved.
// - Empty input yields 0 lines; consecutive '\n' yield empty lines ("").
// - Embedded NUL bytes are preserved.
//
// Example (callback API — preferred for single-pass reading):
//   // 1. Read all lines to a vector:
//   std::vector<std::string> lines;
//   ABSL_RETURN_IF_ERROR(ForEachLine(path, [&](absl::string_view line) {
//     lines.emplace_back(line);
//   }));
//
//   // 2. Stop early without error:
//   bool found = false;
//   ABSL_RETURN_IF_ERROR(ForEachLine(path, [&](absl::string_view line) {
//     if (line == "needle") {
//       found = true;
//       return LineReader::kStop;
//     }
//     return LineReader::kContinue;
//   }));
//
//   // 3. Parse one integer per line, propagating parse errors:
//   std::vector<int> numbers;
//   ABSL_RETURN_IF_ERROR(ForEachLine(path, [&](absl::string_view line) {
//     if (!absl::SimpleAtoi(line, &numbers.emplace_back())) {
//       return absl::InvalidArgumentError("not a number");
//     }
//     return absl::OkStatus();
//   }));
//
// Example (pull API — for fine-grained parsing):
//   ABSL_ASSIGN_OR_RETURN(LineReader reader,
//                         LineReader::Open(path, LineReader::Defaults()));
//   while (true) {
//     ABSL_ASSIGN_OR_RETURN(std::optional<absl::string_view> line,
//                           reader.NextLine());
//     if (!line.has_value()) break;
//     ...
//   }
//
// Example (in-memory input with custom options):
//   std::vector<std::string> lines;
//   LineReader reader =
//       LineReader::FromString("first\nsecond\n", {.max_line_bytes = 1024});
//   ABSL_RETURN_IF_ERROR(reader.ForEachLine([&](absl::string_view line) {
//     lines.emplace_back(line);
//   }));
class LineReader final {
 public:
  // Controls whether ForEachLine() continues reading or stops cleanly.
  enum class Termination {
    kContinue,
    kStop,
  };
  static constexpr Termination kContinue = Termination::kContinue;
  static constexpr Termination kStop = Termination::kStop;

  struct Options {
    // Maximum length (in bytes) of a single yielded line (excluding trailing
    // "\n" / "\r\n"), enforced while streaming before allocating past the cap.
    // Must be non-negative. Violations return absl::ResourceExhaustedError.
    int64_t max_line_bytes = int64_t{64} * 1024 * 1024;
    // Maximum total raw (decompressed) bytes read from the source, including
    // line terminators (protects against decompression bombs). Must be
    // non-negative.
    int64_t max_total_bytes = int64_t{1} * 1024 * 1024 * 1024;
  };

  // Returns default options with safety limits (64 MiB per line, 1 GiB total).
  static constexpr Options Defaults() { return Options{}; }

  // Opens `filename` for streaming line reads. Automatically decompresses
  // supported compressed formats (e.g., `.gz`, `.bz2`) based on extension.
  static absl::StatusOr<LineReader> Open(absl::string_view filename,
                                         const Options& options);

  // Reads lines from an in-memory string without copying `content`.
  // `content` must outlive the returned LineReader.
  static LineReader FromString(absl::string_view content
                                   ABSL_ATTRIBUTE_LIFETIME_BOUND,
                               const Options& options);

  LineReader(const LineReader&) = delete;
  LineReader& operator=(const LineReader&) = delete;
  LineReader(LineReader&&) noexcept;
  LineReader& operator=(LineReader&&) noexcept;
  ~LineReader();

  // Reads and returns the next line, or std::nullopt at clean EOF.
  //
  // The returned string_view remains valid until the next non-const call on
  // this reader or its destruction.
  absl::StatusOr<std::optional<absl::string_view>> NextLine()
      ABSL_ATTRIBUTE_LIFETIME_BOUND;

  // Invokes `callback` for each remaining line, stopping on EOF, a read or
  // resource-exhaustion error, a callback error, or LineReader::kStop.
  //
  // `callback` must be invocable with `absl::string_view` and return one of:
  // - `void`: continues until EOF or a read/resource-exhaustion error.
  // - `Termination` (`LineReader::kContinue` / `LineReader::kStop`): stops
  //   with OK status when `kStop` is returned, or with a non-OK status on a
  //   read/resource-exhaustion error.
  // - `absl::Status`: stops on the first non-OK status returned by `callback`
  //   or on a read/resource-exhaustion error, returning that status.
  // - `absl::StatusOr<Termination>`: stops on `kStop` (returning OK), on a
  //   non-OK callback status, or on a read/resource-exhaustion error.
  template <typename Callback>
  absl::Status ForEachLine(Callback&& callback);

 private:
  class Impl;

  explicit LineReader(std::unique_ptr<Impl> impl);

  std::unique_ptr<Impl> impl_;
};

// Convenience free functions for single-pass file reading.
template <typename Callback>
absl::Status ForEachLine(absl::string_view filename, Callback&& callback);
template <typename Callback>
absl::Status ForEachLine(absl::string_view filename,
                         const LineReader::Options& options,
                         Callback&& callback);

// --- Inline template implementations ---

template <typename Callback>
absl::Status LineReader::ForEachLine(Callback&& callback) {
  using Result =
      std::decay_t<std::invoke_result_t<Callback&, absl::string_view>>;
  static_assert(std::is_void_v<Result> || std::is_same_v<Result, Termination> ||
                    std::is_same_v<Result, absl::Status> ||
                    std::is_same_v<Result, absl::StatusOr<Termination>>,
                "ForEachLine callback must return void, "
                "LineReader::Termination, absl::Status, or "
                "absl::StatusOr<LineReader::Termination>.");
  while (true) {
    ABSL_ASSIGN_OR_RETURN(std::optional<absl::string_view> line, NextLine());
    if (!line.has_value()) {
      return absl::OkStatus();
    }
    if constexpr (std::is_void_v<Result>) {
      std::invoke(callback, *line);
    } else if constexpr (std::is_same_v<Result, Termination>) {
      if (std::invoke(callback, *line) == kStop) {
        return absl::OkStatus();
      }
    } else if constexpr (std::is_same_v<Result, absl::Status>) {
      ABSL_RETURN_IF_ERROR(std::invoke(callback, *line));
    } else if constexpr (std::is_same_v<Result, absl::StatusOr<Termination>>) {
      ABSL_ASSIGN_OR_RETURN(const Termination control,
                            std::invoke(callback, *line));
      if (control == kStop) {
        return absl::OkStatus();
      }
    }
  }
}

template <typename Callback>
absl::Status ForEachLine(absl::string_view filename, Callback&& callback) {
  return ForEachLine(filename, LineReader::Defaults(),
                     std::forward<Callback>(callback));
}

template <typename Callback>
absl::Status ForEachLine(absl::string_view filename,
                         const LineReader::Options& options,
                         Callback&& callback) {
  ABSL_ASSIGN_OR_RETURN(LineReader reader, LineReader::Open(filename, options));
  return reader.ForEachLine(std::forward<Callback>(callback));
}

}  // namespace operations_research

#endif  // ORTOOLS_UTIL_LINE_READER_H_
