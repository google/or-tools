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

#include "ortools/util/line_reader.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/log/check.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "ortools/base/basictypes.h"
#include "ortools/base/bzip2file.h"
#include "ortools/base/file.h"
#include "ortools/base/gzipfile.h"
#include "ortools/base/helpers.h"
#include "ortools/base/options.h"

namespace operations_research {
namespace {

constexpr int64_t kUnlimited = std::numeric_limits<int64_t>::max();

void ValidateOptions(const LineReader::Options& options) {
  CHECK_GE(options.max_line_bytes, 0);
  CHECK_GE(options.max_total_bytes, 0);
}

struct FileCloser {
  void operator()(File* absl_nonnull file) const {
    file->Close(file::Defaults()).IgnoreError();
  }
};

using FilePtr = std::unique_ptr<File, FileCloser>;

absl::string_view StripTrailingCr(absl::string_view s) {
  if (!s.empty() && s.back() == '\r') {
    s.remove_suffix(1);
  }
  return s;
}

// Abstract byte-chunk producer backing a BoundedByteStream.
class ChunkSource {
 public:
  ChunkSource() = default;
  ChunkSource(const ChunkSource&) = delete;
  ChunkSource& operator=(const ChunkSource&) = delete;
  virtual ~ChunkSource() = default;

  // Returns the next non-empty chunk, an empty string_view at clean EOF, or a
  // non-OK status on error. Must not be called again after returning an empty
  // string_view. `max_bytes` is a positive read-ahead hint so streaming
  // sources avoid reading or decompressing past `max_total_bytes`. The
  // returned view remains valid until the next NextChunk() call or destruction
  // of this ChunkSource.
  virtual absl::StatusOr<absl::string_view> NextChunk(int64_t max_bytes) = 0;
};

class FileSource final : public ChunkSource {
 public:
  static constexpr int64_t kBufferSize = 64 * 1024;

  explicit FileSource(absl_nonnull FilePtr file)
      : file_(std::move(file)),
        buffer_(std::make_unique_for_overwrite<char[]>(kBufferSize)) {}

  absl::StatusOr<absl::string_view> NextChunk(int64_t max_bytes) override {
    CHECK_GT(max_bytes, 0);
    CHECK(file_ != nullptr);
    const int64_t read_size = std::min(kBufferSize, max_bytes);
    int64_t bytes_read = -1;
    const absl::Status status =
        file::ReadToBuffer(file_.get(), buffer_.get(), read_size, &bytes_read,
                           file::PartialRead());
    if (!status.ok() && !absl::IsOutOfRange(status)) {
      return status;
    }
    if (bytes_read > 0) {
      return absl::string_view(buffer_.get(), static_cast<size_t>(bytes_read));
    }
    // EOF reached: release ownership from `file_` so we close explicitly and
    // propagate any Close() error (e.g., truncated gzip/bzip2 stream).
    ABSL_RETURN_IF_ERROR(file_.release()->Close(file::Defaults()));
    return absl::string_view();
  }

 private:
  // Released on EOF so Close() errors propagate before ~FileSource().
  absl_nullable FilePtr file_;
  absl_nonnull std::unique_ptr<char[]> buffer_;
};

// Couples an optional ChunkSource with its unconsumed slice and total-byte
// budget so `unread_` can never outlive `source_`.
class BoundedByteStream {
 public:
  BoundedByteStream(absl_nonnull std::unique_ptr<ChunkSource> source,
                    int64_t max_total_bytes)
      : source_(std::move(source)), max_total_bytes_(max_total_bytes) {}
  BoundedByteStream(absl::string_view content, int64_t max_total_bytes)
      : unread_(content), max_total_bytes_(max_total_bytes) {}
  BoundedByteStream(const BoundedByteStream&) = delete;
  BoundedByteStream& operator=(const BoundedByteStream&) = delete;

  absl::string_view unread() const { return unread_; }

  // Ensures `unread()` is non-empty, refilling from `source_` if needed.
  // Returns true if data is available, false at clean EOF.
  absl::StatusOr<bool> EnsureData() {
    if (!unread_.empty()) {
      return true;
    }
    if (source_ == nullptr) {
      return false;
    }
    const int64_t remaining = max_total_bytes_ - total_bytes_;
    const int64_t max_bytes =
        remaining < kUnlimited ? remaining + 1 : kUnlimited;
    ABSL_ASSIGN_OR_RETURN(const absl::string_view chunk,
                          source_->NextChunk(max_bytes));
    if (chunk.empty()) {
      Close();
      return false;
    }
    unread_ = chunk;
    return true;
  }

  // Consumes `bytes` from `unread()`, enforcing `max_total_bytes_`.
  absl::StatusOr<absl::string_view> Advance(size_t bytes) {
    CHECK_LE(bytes, unread_.size());
    const int64_t n = static_cast<int64_t>(bytes);
    if (n > max_total_bytes_ - total_bytes_) {
      return absl::ResourceExhaustedError(absl::StrCat(
          "Input exceeds max_total_bytes (", max_total_bytes_, ")"));
    }
    total_bytes_ += n;
    const absl::string_view slice = unread_.substr(0, bytes);
    unread_.remove_prefix(bytes);
    return slice;
  }

  void Close() {
    unread_ = {};
    source_.reset();
  }

 private:
  absl_nullable std::unique_ptr<ChunkSource> source_;
  absl::string_view unread_;
  int64_t total_bytes_ = 0;
  int64_t max_total_bytes_;
};

// Accumulates a single multi-chunk line while strictly enforcing
// `buffer_.size() <= max_line_bytes_` and handling CRLF split across chunks.
class LineBuffer {
 public:
  explicit LineBuffer(int64_t max_line_bytes)
      : max_line_bytes_(max_line_bytes) {}
  LineBuffer(const LineBuffer&) = delete;
  LineBuffer& operator=(const LineBuffer&) = delete;

  int64_t max_line_bytes() const { return max_line_bytes_; }

  // Clears contents while retaining allocated capacity for the next line.
  void Clear() {
    buffer_.clear();
    pending_cr_ = false;
  }

  // Clears contents and releases allocated memory (used on EOF/error).
  void Reset() {
    buffer_ = {};
    pending_cr_ = false;
  }

  // Appends a non-empty intermediate chunk (containing no '\n'). Returns false
  // if appending would exceed `max_line_bytes_`.
  bool AppendChunk(absl::string_view chunk) {
    CHECK(!chunk.empty());
    if (!FlushPendingCr()) {
      return false;
    }
    if (chunk.back() == '\r') {
      chunk.remove_suffix(1);
      pending_cr_ = true;
    }
    return AppendBytes(chunk);
  }

  // Finalizes a line at '\n' (with '\n' already stripped from `tail`),
  // stripping any trailing '\r' including one split across the previous chunk.
  // Returns std::nullopt if the resulting line exceeds `max_line_bytes_`.
  std::optional<absl::string_view> FinishAtNewline(absl::string_view tail) {
    if (tail.empty()) {
      // Split CRLF: drop any pending '\r' from the previous chunk.
      pending_cr_ = false;
      return buffer_;
    }
    if (!FlushPendingCr() || !AppendBytes(StripTrailingCr(tail))) {
      return std::nullopt;
    }
    return buffer_;
  }

  // Finalizes a trailing line at EOF (no terminating '\n'). Any pending '\r'
  // is standalone and preserved. Returns std::nullopt if it exceeds
  // `max_line_bytes_`.
  std::optional<absl::string_view> FinishAtEof() {
    if (!FlushPendingCr()) {
      return std::nullopt;
    }
    return buffer_;
  }

 private:
  bool FlushPendingCr() {
    if (!pending_cr_) {
      return true;
    }
    pending_cr_ = false;
    return AppendBytes("\r");
  }

  bool AppendBytes(absl::string_view bytes) {
    const int64_t remaining =
        max_line_bytes_ - static_cast<int64_t>(buffer_.size());
    if (static_cast<int64_t>(bytes.size()) > remaining) {
      return false;
    }
    buffer_.append(bytes.data(), bytes.size());
    return true;
  }

  std::string buffer_;
  bool pending_cr_ = false;
  int64_t max_line_bytes_;
};

}  // namespace

class LineReader::Impl final {
 public:
  Impl(absl_nonnull std::unique_ptr<ChunkSource> source,
       const LineReader::Options& options)
      : stream_(std::move(source), options.max_total_bytes),
        line_buffer_(options.max_line_bytes) {}
  Impl(absl::string_view content, const LineReader::Options& options)
      : stream_(content, options.max_total_bytes),
        line_buffer_(options.max_line_bytes) {}
  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;

  absl::StatusOr<std::optional<absl::string_view>> NextLine() {
    if (!sticky_status_.ok()) {
      return sticky_status_;
    }
    absl::StatusOr<std::optional<absl::string_view>> result = NextLineImpl();
    if (!result.ok()) {
      return Fail(std::move(result).status());
    }
    if (result->has_value()) {
      ++line_number_;
    }
    return result;
  }

 private:
  absl::StatusOr<std::optional<absl::string_view>> NextLineImpl() {
    ABSL_ASSIGN_OR_RETURN(const bool has_data, stream_.EnsureData());
    if (!has_data) {
      line_buffer_.Reset();
      return std::nullopt;
    }

    // Fast path: the entire line is already in `stream_.unread()` (zero-copy).
    if (const size_t nl = stream_.unread().find('\n');
        nl != absl::string_view::npos) {
      ABSL_ASSIGN_OR_RETURN(absl::string_view line, stream_.Advance(nl + 1));
      line.remove_suffix(1);  // Strip '\n'.
      line = StripTrailingCr(line);
      if (static_cast<int64_t>(line.size()) > line_buffer_.max_line_bytes()) {
        return LineTooLongError();
      }
      return line;
    }

    // Slow path: line spans multiple chunks or ends at EOF without '\n'.
    return ReadMultichunkLine();
  }

  absl::StatusOr<std::optional<absl::string_view>> ReadMultichunkLine() {
    line_buffer_.Clear();
    while (true) {
      ABSL_ASSIGN_OR_RETURN(const absl::string_view chunk,
                            stream_.Advance(stream_.unread().size()));
      if (!line_buffer_.AppendChunk(chunk)) {
        return LineTooLongError();
      }

      ABSL_ASSIGN_OR_RETURN(const bool has_data, stream_.EnsureData());
      if (!has_data) {
        const std::optional<absl::string_view> line =
            line_buffer_.FinishAtEof();
        if (!line.has_value()) {
          return LineTooLongError();
        }
        return *line;
      }

      const size_t nl = stream_.unread().find('\n');
      if (nl == absl::string_view::npos) {
        continue;
      }

      ABSL_ASSIGN_OR_RETURN(absl::string_view tail, stream_.Advance(nl + 1));
      tail.remove_suffix(1);  // Strip '\n'.
      const std::optional<absl::string_view> line =
          line_buffer_.FinishAtNewline(tail);
      if (!line.has_value()) {
        return LineTooLongError();
      }
      return *line;
    }
  }

  absl::Status LineTooLongError() const {
    return absl::ResourceExhaustedError(
        absl::StrCat("Line ", line_number_ + 1, " exceeds max_line_bytes (",
                     line_buffer_.max_line_bytes(), ")"));
  }

  absl::Status Fail(absl::Status status) {
    sticky_status_ = std::move(status);
    stream_.Close();
    line_buffer_.Reset();
    return sticky_status_;
  }

  BoundedByteStream stream_;
  LineBuffer line_buffer_;
  int64_t line_number_ = 0;
  absl::Status sticky_status_;
};

absl::StatusOr<LineReader> LineReader::Open(absl::string_view filename,
                                            const Options& options) {
  ValidateOptions(options);
  File* raw_file = nullptr;
  ABSL_RETURN_IF_ERROR(file::Open(filename, "r", &raw_file, file::Defaults()));
  CHECK(raw_file != nullptr);
  FilePtr file(raw_file);
  if (absl::EndsWith(filename, ".bz2")) {
    file.reset(BZip2FileReader(filename, file.release(), TAKE_OWNERSHIP));
  } else if (absl::EndsWith(filename, ".gz")) {
    file.reset(GZipFileReader(filename, file.release(), TAKE_OWNERSHIP));
  }
  CHECK(file != nullptr);
  return LineReader(std::make_unique<Impl>(
      std::make_unique<FileSource>(std::move(file)), options));
}

LineReader LineReader::FromString(absl::string_view content,
                                  const Options& options) {
  ValidateOptions(options);
  return LineReader(std::make_unique<Impl>(content, options));
}

LineReader::LineReader(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {
  CHECK(impl_ != nullptr);
}
LineReader::LineReader(LineReader&&) noexcept = default;
LineReader& LineReader::operator=(LineReader&&) noexcept = default;
LineReader::~LineReader() = default;

absl::StatusOr<std::optional<absl::string_view>> LineReader::NextLine() {
  CHECK(impl_ != nullptr) << "LineReader used after move";
  return impl_->NextLine();
}

}  // namespace operations_research
