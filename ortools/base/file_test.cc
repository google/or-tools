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

#include "ortools/base/file.h"

#include <cstdint>
#include <cstdio>
#include <string>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "gtest/gtest.h"
#include "ortools/base/gmock.h"
#include "ortools/base/helpers.h"
#include "ortools/base/options.h"

namespace operations_research {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::StatusIs;

TEST(FileHelpersTest, ReadToBufferFullAndPartial) {
  const std::string path =
      absl::StrCat(::testing::TempDir(), "/read_to_buffer_test.txt");
  ASSERT_THAT(file::SetContents(path, "hello world", file::Defaults()), IsOk());

  File* f = nullptr;
  ASSERT_THAT(file::Open(path, "r", &f, file::Defaults()), IsOk());
  ASSERT_NE(f, nullptr);

  char buf[16];
  int64_t bytes_read = -1;
  EXPECT_THAT(file::ReadToBuffer(f, buf, 5, &bytes_read, file::PartialRead()),
              IsOk());
  EXPECT_EQ(bytes_read, 5);
  EXPECT_EQ(absl::string_view(buf, bytes_read), "hello");

  EXPECT_THAT(file::ReadToBuffer(f, buf, 16, &bytes_read, file::PartialRead()),
              IsOk());
  EXPECT_EQ(bytes_read, 6);
  EXPECT_EQ(absl::string_view(buf, bytes_read), " world");

  EXPECT_THAT(file::ReadToBuffer(f, buf, 16, &bytes_read, file::PartialRead()),
              StatusIs(absl::StatusCode::kOutOfRange));
  EXPECT_EQ(bytes_read, 0);

  EXPECT_THAT(f->Close(file::Defaults()), IsOk());

  // With file::Defaults(), an exact read succeeds and a short read at EOF
  // returns OutOfRangeError.
  ASSERT_THAT(file::Open(path, "r", &f, file::Defaults()), IsOk());
  EXPECT_THAT(file::ReadToBuffer(f, buf, 5, &bytes_read, file::Defaults()),
              IsOk());
  EXPECT_EQ(bytes_read, 5);
  EXPECT_EQ(absl::string_view(buf, bytes_read), "hello");

  EXPECT_THAT(file::ReadToBuffer(f, buf, 16, &bytes_read, file::Defaults()),
              StatusIs(absl::StatusCode::kOutOfRange));
  EXPECT_EQ(bytes_read, 6);
  EXPECT_EQ(absl::string_view(buf, bytes_read), " world");
  EXPECT_THAT(f->Close(file::Defaults()), IsOk());
  std::remove(path.c_str());
}

TEST(FileHelpersTest, ReadToBufferZeroLengthAndInvalidArgs) {
  const std::string path =
      absl::StrCat(::testing::TempDir(), "/read_to_buffer_args_test.txt");
  ASSERT_THAT(file::SetContents(path, "abc", file::Defaults()), IsOk());

  File* f = nullptr;
  ASSERT_THAT(file::Open(path, "r", &f, file::Defaults()), IsOk());

  char buf[4];
  int64_t bytes_read = -1;
  EXPECT_THAT(file::ReadToBuffer(f, buf, 0, &bytes_read, file::PartialRead()),
              IsOk());
  EXPECT_EQ(bytes_read, 0);

  EXPECT_THAT(file::ReadToBuffer(f, buf, 4, nullptr, file::PartialRead()),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(file::ReadToBuffer(f, buf, -1, &bytes_read, file::PartialRead()),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_EQ(bytes_read, -1);
  EXPECT_THAT(file::ReadToBuffer(f, buf, 4, &bytes_read, file::Options(0)),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_EQ(bytes_read, -1);

  EXPECT_THAT(f->Close(file::Defaults()), IsOk());
  std::remove(path.c_str());
}

TEST(FileHelpersTest, ReadFromWriteOnlyFileReportsErrorOnClose) {
  const std::string path =
      absl::StrCat(::testing::TempDir(), "/read_error_test.txt");
  File* f = nullptr;
  ASSERT_THAT(file::Open(path, "w", &f, file::Defaults()), IsOk());

  char buf[4];
  int64_t bytes_read = -1;
  EXPECT_THAT(file::ReadToBuffer(f, buf, 4, &bytes_read, file::PartialRead()),
              StatusIs(absl::StatusCode::kOutOfRange));
  EXPECT_EQ(bytes_read, 0);
  EXPECT_THAT(f->Close(file::Defaults()),
              StatusIs(absl::StatusCode::kInternal));
  std::remove(path.c_str());
}

}  // namespace
}  // namespace operations_research
