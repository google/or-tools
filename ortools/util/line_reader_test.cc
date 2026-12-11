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

#include <cstdint>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "absl/log/check.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "gtest/gtest.h"
#include "ortools/base/gmock.h"
#include "ortools/base/gzipstring.h"
#include "ortools/base/helpers.h"
#include "ortools/base/options.h"
#include "ortools/base/temp_file.h"

namespace operations_research {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::ElementsAre;
using ::testing::IsEmpty;
using ::testing::Not;
using ::testing::Optional;

std::string WriteTempFile(absl::string_view content,
                          absl::string_view suffix = ".txt") {
  absl::StatusOr<std::string> base =
      file::MakeTempFilename(::testing::TempDir(), "line_reader_test");
  CHECK_OK(base.status());
  std::string path = absl::StrCat(*base, suffix);
  CHECK_OK(file::SetContents(path, content, file::Defaults()));
  return path;
}

absl::StatusOr<std::vector<std::string>> ReadAllLines(LineReader& reader) {
  std::vector<std::string> lines;
  while (true) {
    ABSL_ASSIGN_OR_RETURN(std::optional<absl::string_view> line,
                          reader.NextLine());
    if (!line.has_value()) {
      return lines;
    }
    lines.emplace_back(*line);
  }
}

static_assert(std::is_aggregate_v<LineReader::Options>);

absl::StatusOr<std::vector<std::string>> ReadAllFromString(
    absl::string_view content,
    const LineReader::Options& options = LineReader::Defaults()) {
  LineReader reader = LineReader::FromString(content, options);
  return ReadAllLines(reader);
}

absl::StatusOr<std::vector<std::string>> ReadAllFromFile(
    absl::string_view content,
    const LineReader::Options& options = LineReader::Defaults()) {
  const std::string path = WriteTempFile(content);
  ABSL_ASSIGN_OR_RETURN(LineReader reader, LineReader::Open(path, options));
  return ReadAllLines(reader);
}

TEST(LineReaderTest, EmptyInputYieldsNoLines) {
  EXPECT_THAT(ReadAllFromString(""), IsOkAndHolds(IsEmpty()));
  EXPECT_THAT(ReadAllFromFile(""), IsOkAndHolds(IsEmpty()));
}

TEST(LineReaderTest, BasicLfAndCrlfAndTrailingLine) {
  const std::string input = "line1\nline2\r\nline3\nline4";
  EXPECT_THAT(ReadAllFromString(input),
              IsOkAndHolds(ElementsAre("line1", "line2", "line3", "line4")));
  EXPECT_THAT(ReadAllFromFile(input),
              IsOkAndHolds(ElementsAre("line1", "line2", "line3", "line4")));
}

TEST(LineReaderTest, ConsecutiveBlankLines) {
  const std::string input = "\n\r\n\n";
  EXPECT_THAT(ReadAllFromString(input), IsOkAndHolds(ElementsAre("", "", "")));
  EXPECT_THAT(ReadAllFromFile(input), IsOkAndHolds(ElementsAre("", "", "")));
}

TEST(LineReaderTest, StandaloneCarriageReturnPreserved) {
  const std::string input = "a\rb\nc\r\r\nd\r";
  EXPECT_THAT(ReadAllFromString(input),
              IsOkAndHolds(ElementsAre("a\rb", "c\r", "d\r")));
  EXPECT_THAT(ReadAllFromFile(input),
              IsOkAndHolds(ElementsAre("a\rb", "c\r", "d\r")));
}

TEST(LineReaderTest, EmbeddedNulBytesPreserved) {
  const std::string input("a\0b\nc\0\r\nd\0", 10);
  const std::string expected1("a\0b", 3);
  const std::string expected2("c\0", 2);
  const std::string expected3("d\0", 2);
  EXPECT_THAT(ReadAllFromString(input),
              IsOkAndHolds(ElementsAre(expected1, expected2, expected3)));
  EXPECT_THAT(ReadAllFromFile(input),
              IsOkAndHolds(ElementsAre(expected1, expected2, expected3)));
}

TEST(LineReaderTest, MultiChunkLongLines) {
  const std::string line_70k(70 * 1024, 'x');
  const std::string line_1m(1024 * 1024, 'y');
  const std::string input = absl::StrCat(line_70k, "\n\n", line_1m, "\r\ntail");
  EXPECT_THAT(ReadAllFromString(input),
              IsOkAndHolds(ElementsAre(line_70k, "", line_1m, "tail")));
  EXPECT_THAT(ReadAllFromFile(input),
              IsOkAndHolds(ElementsAre(line_70k, "", line_1m, "tail")));
}

TEST(LineReaderTest, SplitCrlfAcross64KiBBoundary) {
  // Place '\r' at byte 65535 (last byte of first 64 KiB chunk) and '\n' at
  // byte 65536 (first byte of second chunk).
  const std::string prefix(65535, 'a');
  const std::string split_crlf = absl::StrCat(prefix, "\r\nsecond\n");
  EXPECT_THAT(ReadAllFromFile(split_crlf),
              IsOkAndHolds(ElementsAre(prefix, "second")));

  // Place '\r' at byte 65535 followed by "\r\n" in the second chunk: only the
  // second '\r' is part of CRLF, so the first '\r' must be preserved.
  const std::string double_cr = absl::StrCat(prefix, "\r\r\nsecond\n");
  EXPECT_THAT(ReadAllFromFile(double_cr),
              IsOkAndHolds(ElementsAre(absl::StrCat(prefix, "\r"), "second")));
}

TEST(LineReaderTest, IdempotentEof) {
  LineReader reader =
      LineReader::FromString("one\ntwo\n", LineReader::Defaults());
  EXPECT_THAT(reader.NextLine(),
              IsOkAndHolds(Optional(absl::string_view("one"))));
  EXPECT_THAT(reader.NextLine(),
              IsOkAndHolds(Optional(absl::string_view("two"))));
  EXPECT_THAT(reader.NextLine(), IsOkAndHolds(std::nullopt));
  EXPECT_THAT(reader.NextLine(), IsOkAndHolds(std::nullopt));
}

TEST(LineReaderTest, MoveSemantics) {
  const std::string path = WriteTempFile("first\nsecond\nthird\n");
  absl::StatusOr<LineReader> reader =
      LineReader::Open(path, LineReader::Defaults());
  ASSERT_THAT(reader, IsOk());
  EXPECT_THAT(reader->NextLine(),
              IsOkAndHolds(Optional(absl::string_view("first"))));

  LineReader moved_ctor(std::move(*reader));
  EXPECT_THAT(moved_ctor.NextLine(),
              IsOkAndHolds(Optional(absl::string_view("second"))));

  LineReader moved_assign =
      LineReader::FromString("ignored\n", LineReader::Defaults());
  moved_assign = std::move(moved_ctor);
  EXPECT_THAT(moved_assign.NextLine(),
              IsOkAndHolds(Optional(absl::string_view("third"))));
  EXPECT_THAT(moved_assign.NextLine(), IsOkAndHolds(std::nullopt));
}

TEST(LineReaderTest, MissingFileReturnsNotFound) {
  const std::string missing =
      absl::StrCat(::testing::TempDir(), "/does_not_exist_line_reader.txt");
  EXPECT_THAT(LineReader::Open(missing, LineReader::Defaults()),
              StatusIs(absl::StatusCode::kNotFound));
  EXPECT_THAT(ForEachLine(missing, [](absl::string_view) {}),
              StatusIs(absl::StatusCode::kNotFound));
}

TEST(LineReaderTest, ForEachLineDispatchAllFourReturnTypes) {
  const std::string path = WriteTempFile("a\nb\nc\n");

  // 1. void callback reads all lines.
  {
    std::vector<std::string> lines;
    EXPECT_THAT(
        ForEachLine(path,
                    [&](absl::string_view line) { lines.emplace_back(line); }),
        IsOk());
    EXPECT_THAT(lines, ElementsAre("a", "b", "c"));
  }

  // 2. Termination callback stops cleanly with OK status on kStop.
  {
    absl::StatusOr<LineReader> reader =
        LineReader::Open(path, LineReader::Defaults());
    ASSERT_THAT(reader, IsOk());
    std::vector<std::string> lines;
    EXPECT_THAT(reader->ForEachLine([&](absl::string_view line) {
      lines.emplace_back(line);
      return line == "b" ? LineReader::kStop : LineReader::kContinue;
    }),
                IsOk());
    EXPECT_THAT(lines, ElementsAre("a", "b"));
    // Reader remains valid after kStop and can continue.
    EXPECT_THAT(reader->NextLine(),
                IsOkAndHolds(Optional(absl::string_view("c"))));
  }

  // 3. absl::Status callback stops on first non-OK status.
  {
    absl::StatusOr<LineReader> reader =
        LineReader::Open(path, LineReader::Defaults());
    ASSERT_THAT(reader, IsOk());
    std::vector<std::string> partial;
    EXPECT_THAT(reader->ForEachLine([&](absl::string_view line) {
      partial.emplace_back(line);
      if (line == "b") {
        return absl::CancelledError("stop");
      }
      return absl::OkStatus();
    }),
                StatusIs(absl::StatusCode::kCancelled));
    EXPECT_THAT(partial, ElementsAre("a", "b"));
    EXPECT_THAT(reader->NextLine(),
                IsOkAndHolds(Optional(absl::string_view("c"))));
  }

  // 4. absl::StatusOr<Termination> supports both clean kStop and errors.
  {
    std::vector<std::string> lines;
    EXPECT_THAT(ForEachLine(path,
                            [&](absl::string_view line)
                                -> absl::StatusOr<LineReader::Termination> {
                              lines.emplace_back(line);
                              return line == "a" ? LineReader::kStop
                                                 : LineReader::kContinue;
                            }),
                IsOk());
    EXPECT_THAT(lines, ElementsAre("a"));

    EXPECT_THAT(ForEachLine(path,
                            [](absl::string_view line)
                                -> absl::StatusOr<LineReader::Termination> {
                              if (line == "b") {
                                return absl::InvalidArgumentError("bad line");
                              }
                              return LineReader::kContinue;
                            }),
                StatusIs(absl::StatusCode::kInvalidArgument));
  }

  // Free function with options enforces limits.
  EXPECT_THAT(
      ForEachLine(path, {.max_total_bytes = 3}, [](absl::string_view) {}),
      StatusIs(absl::StatusCode::kResourceExhausted));
}

TEST(LineReaderTest, FromStringWithDesignatedInitializers) {
  constexpr LineReader::Options kDefaults = LineReader::Defaults();
  constexpr LineReader::Options kLineOnly{.max_line_bytes = 1024};
  static_assert(kLineOnly.max_line_bytes == 1024);
  static_assert(kLineOnly.max_total_bytes == kDefaults.max_total_bytes);

  std::vector<std::string> lines;
  LineReader reader =
      LineReader::FromString("first\nsecond\n", {.max_line_bytes = 1024});
  EXPECT_THAT(reader.ForEachLine(
                  [&](absl::string_view line) { lines.emplace_back(line); }),
              IsOk());
  EXPECT_THAT(lines, ElementsAre("first", "second"));
}

TEST(LineReaderTest, MaxLineBytesCountsStrippedLength) {
  const LineReader::Options opts{.max_line_bytes = 5};
  // Exact boundary with LF, CRLF, and trailing EOF line.
  EXPECT_THAT(ReadAllFromString("12345\n12345\r\n12345", opts),
              IsOkAndHolds(ElementsAre("12345", "12345", "12345")));
  EXPECT_THAT(ReadAllFromFile("12345\n12345\r\n12345", opts),
              IsOkAndHolds(ElementsAre("12345", "12345", "12345")));

  // Exceeded by 1 byte (LF, CRLF, and standalone '\r' at EOF).
  EXPECT_THAT(ReadAllFromString("123456\n", opts),
              StatusIs(absl::StatusCode::kResourceExhausted));
  EXPECT_THAT(ReadAllFromFile("123456\n", opts),
              StatusIs(absl::StatusCode::kResourceExhausted));
  EXPECT_THAT(ReadAllFromString("123456\r\n", opts),
              StatusIs(absl::StatusCode::kResourceExhausted));
  EXPECT_THAT(ReadAllFromFile("12345\r", opts),
              StatusIs(absl::StatusCode::kResourceExhausted));

  // Zero limit allows only empty lines.
  const LineReader::Options zero_opts{.max_line_bytes = 0};
  EXPECT_THAT(ReadAllFromString("\n\r\n", zero_opts),
              IsOkAndHolds(ElementsAre("", "")));
  EXPECT_THAT(ReadAllFromFile("\n\r\n", zero_opts),
              IsOkAndHolds(ElementsAre("", "")));
  EXPECT_THAT(ReadAllFromFile("a\n", zero_opts),
              StatusIs(absl::StatusCode::kResourceExhausted));
  EXPECT_THAT(ReadAllFromFile("\r", zero_opts),
              StatusIs(absl::StatusCode::kResourceExhausted));
}

TEST(LineReaderTest, MaxLineBytesAcrossChunkBoundary) {
  const std::string exact(65535, 'a');
  const LineReader::Options opts{.max_line_bytes = 65535};

  // Split CRLF at exact 65535 boundary: '\r' at byte 65535, '\n' at byte 65536.
  EXPECT_THAT(ReadAllFromFile(absl::StrCat(exact, "\r\nnext\n"), opts),
              IsOkAndHolds(ElementsAre(exact, "next")));

  // Split '\r' followed by non-'\n' exceeds 65535.
  EXPECT_THAT(ReadAllFromFile(absl::StrCat(exact, "\rx\n"), opts),
              StatusIs(absl::StatusCode::kResourceExhausted));

  // Split '\r' followed by "\r\n" leaves one '\r' in the line -> 65536 > 65535.
  EXPECT_THAT(ReadAllFromFile(absl::StrCat(exact, "\r\r\n"), opts),
              StatusIs(absl::StatusCode::kResourceExhausted));

  // Split '\r' followed by EOF -> standalone '\r' kept -> 65536 > 65535.
  EXPECT_THAT(ReadAllFromFile(absl::StrCat(exact, "\r"), opts),
              StatusIs(absl::StatusCode::kResourceExhausted));

  // Exceeding cap across multiple chunks fails with ResourceExhausted.
  EXPECT_THAT(ReadAllFromFile(std::string(200 * 1024, 'z'),
                              {.max_line_bytes = 70 * 1024}),
              StatusIs(absl::StatusCode::kResourceExhausted));
}

TEST(LineReaderTest, MaxTotalBytesAndStickyError) {
  // "abc\r\nde" is 7 raw bytes.
  EXPECT_THAT(ReadAllFromString("abc\r\nde", {.max_total_bytes = 7}),
              IsOkAndHolds(ElementsAre("abc", "de")));
  EXPECT_THAT(ReadAllFromFile("abc\r\nde", {.max_total_bytes = 7}),
              IsOkAndHolds(ElementsAre("abc", "de")));

  // 6-byte cap allows line 1 ("abc\r\n" = 5 bytes) then fails on line 2 and
  // latches the error for subsequent calls.
  const std::string path = WriteTempFile("abc\r\nde");
  absl::StatusOr<LineReader> reader =
      LineReader::Open(path, {.max_total_bytes = 6});
  ASSERT_THAT(reader, IsOk());
  EXPECT_THAT(reader->NextLine(),
              IsOkAndHolds(Optional(absl::string_view("abc"))));
  EXPECT_THAT(reader->NextLine(),
              StatusIs(absl::StatusCode::kResourceExhausted));
  EXPECT_THAT(reader->NextLine(),
              StatusIs(absl::StatusCode::kResourceExhausted));

  // Blank lines count toward max_total_bytes.
  EXPECT_THAT(ReadAllFromFile("\n\n\n\n", {.max_total_bytes = 3}),
              StatusIs(absl::StatusCode::kResourceExhausted));

  // Zero limit allows empty input but rejects even a single '\n'.
  EXPECT_THAT(ReadAllFromFile("", {.max_total_bytes = 0}),
              IsOkAndHolds(IsEmpty()));
  EXPECT_THAT(ReadAllFromFile("\n", {.max_total_bytes = 0}),
              StatusIs(absl::StatusCode::kResourceExhausted));
}

TEST(LineReaderTest, NegativeOptionsDie) {
  const std::string path = WriteTempFile("a\n");
  EXPECT_DEATH((void)LineReader::Open(path, {.max_line_bytes = -1}), "");
  EXPECT_DEATH((void)LineReader::Open(path, {.max_total_bytes = -1}), "");
  EXPECT_DEATH((void)LineReader::FromString("a\n", {.max_line_bytes = -1}), "");
  EXPECT_DEATH((void)LineReader::FromString("a\n", {.max_total_bytes = -1}),
               "");
}

TEST(LineReaderTest, GzipValidCorruptAndBomb) {
  std::string compressed;
  GzipString("alpha\r\nbeta\ngamma", &compressed);
  const std::string gz_path = WriteTempFile(compressed, ".gz");
  absl::StatusOr<LineReader> reader =
      LineReader::Open(gz_path, LineReader::Defaults());
  ASSERT_THAT(reader, IsOk());
  EXPECT_THAT(ReadAllLines(*reader),
              IsOkAndHolds(ElementsAre("alpha", "beta", "gamma")));

  // Truncated/corrupt gzip must report an error instead of clean EOF.
  const std::string truncated_path =
      WriteTempFile(compressed.substr(0, compressed.size() / 2), ".gz");
  absl::StatusOr<LineReader> bad_reader =
      LineReader::Open(truncated_path, LineReader::Defaults());
  ASSERT_THAT(bad_reader, IsOk());
  EXPECT_THAT(ReadAllLines(*bad_reader), Not(IsOk()));

  // Gzip decompression bomb of 2 MiB of '\n' stopped by max_total_bytes.
  std::string bomb_compressed;
  GzipString(std::string(2 * 1024 * 1024, '\n'), &bomb_compressed);
  const std::string bomb_path = WriteTempFile(bomb_compressed, ".gz");
  absl::StatusOr<LineReader> bomb_reader =
      LineReader::Open(bomb_path, {.max_total_bytes = 1024});
  ASSERT_THAT(bomb_reader, IsOk());
  EXPECT_THAT(ReadAllLines(*bomb_reader),
              StatusIs(absl::StatusCode::kResourceExhausted));
}

TEST(LineReaderTest, Bzip2ValidAndTruncated) {
  // bzip2-compressed "alpha\r\nbeta\ngamma".
  static constexpr unsigned char kValidBz2[] = {
      0x42, 0x5a, 0x68, 0x39, 0x31, 0x41, 0x59, 0x26, 0x53, 0x59, 0x2c,
      0xb7, 0xb9, 0x78, 0x00, 0x00, 0x03, 0x41, 0x80, 0x00, 0x12, 0x32,
      0xc6, 0x44, 0x00, 0x20, 0x00, 0x22, 0x1a, 0x06, 0x8d, 0x08, 0x06,
      0x9a, 0x68, 0x10, 0xc8, 0xf4, 0xee, 0x10, 0xaa, 0xc2, 0x5e, 0x2e,
      0xe4, 0x8a, 0x70, 0xa1, 0x20, 0x59, 0x6f, 0x72, 0xf0};
  const absl::string_view valid_bz2(reinterpret_cast<const char*>(kValidBz2),
                                    sizeof(kValidBz2));
  const std::string bz2_path = WriteTempFile(valid_bz2, ".bz2");
  absl::StatusOr<LineReader> reader =
      LineReader::Open(bz2_path, LineReader::Defaults());
  ASSERT_THAT(reader, IsOk());
  EXPECT_THAT(ReadAllLines(*reader),
              IsOkAndHolds(ElementsAre("alpha", "beta", "gamma")));

  const std::string truncated_path =
      WriteTempFile(valid_bz2.substr(0, valid_bz2.size() / 2), ".bz2");
  absl::StatusOr<LineReader> bad_reader =
      LineReader::Open(truncated_path, LineReader::Defaults());
  ASSERT_THAT(bad_reader, IsOk());
  EXPECT_FALSE(ReadAllLines(*bad_reader).ok());
}

}  // namespace
}  // namespace operations_research
