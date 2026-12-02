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

#include "ortools/base/recordio.h"

#include <zlib.h>

#include <cstdint>
#include <memory>
#include <string>

#include "absl/log/log.h"
#include "ortools/base/file.h"
#include "ortools/base/options.h"

namespace ORTOOLS_RECORDIO_NAMESPACE {
const int RecordWriter::kMagicNumber = 0x3ed7230a;

RecordWriter::RecordWriter(File* file) : file_(file), use_compression_(true) {}

RecordWriter::~RecordWriter() { Close(); }

bool RecordWriter::Close() {
  if (file_ == nullptr) {
    return true;
  }
  const bool result = file_->Close(file::Defaults()).ok();
  // Note that ortools/base/file.h File::Close() does `delete this`.
  file_ = nullptr;
  return result;
}

void RecordWriter::set_use_compression(bool use_compression) {
  use_compression_ = use_compression;
}

std::string RecordWriter::Compress(std::string const& s) const {
  const unsigned long source_size = s.size();  // NOLINT
  const char* source = s.c_str();

  unsigned long dsize = source_size + (source_size * 0.1f) + 16;  // NOLINT
  auto destination = std::make_unique_for_overwrite<char[]>(dsize);
  // Use compress() from zlib.h.
  const int result =
      compress(reinterpret_cast<unsigned char*>(destination.get()), &dsize,
               reinterpret_cast<const unsigned char*>(source), source_size);

  if (result != Z_OK) {
    LOG(FATAL) << "Compress error occurred! Error code: " << result;
  }
  return std::string(destination.get(), dsize);
}

RecordReader::RecordReader(File* const file) : file_(file) {}

RecordReader::~RecordReader() { Close(); }

bool RecordReader::Close() {
  if (file_ == nullptr) {
    return true;
  }
  const bool result = file_->Close(file::Defaults()).ok();
  // Note that ortools/base/file.h File::Close() does `delete this`.
  file_ = nullptr;
  return result;
}

bool RecordReader::Uncompress(const char* const source, uint64_t source_size,
                              char* const output_buffer,
                              uint64_t output_size) const {
  unsigned long result_size = output_size;  // NOLINT
  // Use uncompress() from zlib.h
  const int result =
      uncompress(reinterpret_cast<unsigned char*>(output_buffer), &result_size,
                 reinterpret_cast<const unsigned char*>(source), source_size);
  if (result != Z_OK) {
    LOG(DFATAL) << "Uncompress error occurred! Error code: " << result;
    return false;
  }
  if (uint64_t{result_size} != output_size) {
    LOG(DFATAL) << "Uncompress size mismatch: got " << result_size
                << ", expected " << output_size;
    return false;
  }
  return true;
}
}  // namespace ORTOOLS_RECORDIO_NAMESPACE
