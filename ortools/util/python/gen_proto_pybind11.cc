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

// A binary that generates the pybind11 wrapper code for a proto.
// When invoked with `--name=Foo --namespace_name=a::b --roots=foo.Bar,foo.Baz
// --output_filebase=path/to/file`, it defines the following functions:
//   `a::b::DefinePybindWrapperForFoo(pybind11::module& m);`
// The function declaration (resp. definition) are written to
// <output_filebase>.h (resp. <output_filebase>.cc).

#include <fstream>
#include <ios>
#include <sstream>
#include <string>
#include <vector>

#include "absl/flags/flag.h"
#include "absl/log/check.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "absl/strings/string_view.h"
#include "absl/strings/strip.h"
#include "absl/strings/substitute.h"
#include "google/protobuf/descriptor.h"
#include "google/protobuf/descriptor.pb.h"
#include "ortools/base/init_google.h"
#include "ortools/util/python/wrappers.h"

ABSL_FLAG(std::string, name, "", "The name of the rule.");
ABSL_FLAG(std::string, namespace_name, "", "The namespace of the rule.");
ABSL_FLAG(std::string, roots, "",
          "The root protos to generate the wrapper code for.");
ABSL_FLAG(std::string, output_filebase, "", "The output file base.");
ABSL_FLAG(std::string, descriptor_set, "",
          "The descriptor set where the roots are located.");

namespace operations_research::util::python {
namespace {

google::protobuf::FileDescriptorSet LoadFileDescriptorSet(
    const absl::string_view filename) {
  google::protobuf::FileDescriptorSet file_descriptor_set;
  std::ifstream file(std::string(filename), std::ios::binary);
  QCHECK(file.is_open()) << "failed to open file: '" << filename << "'";
  std::stringstream buffer;
  buffer << file.rdbuf();
  QCHECK(file_descriptor_set.ParseFromString(buffer.str()))
      << "failed to parse file descriptor set: '" << filename << "'";
  return file_descriptor_set;
}

void GenerateHFile(const absl::string_view name,
                   const absl::string_view namespace_name,
                   const absl::string_view h_file) {
  std::ofstream file;
  file.open(std::string(h_file));
  QCHECK(file.is_open()) << "failed to open file: '" << h_file << "'";
  file << absl::Substitute(
      R"(
// This is a generated file, do not edit.
#include "pybind11/pybind11.h"

namespace $1::python {

void DefinePybindWrapperFor$0(pybind11::module& m);

})",
      name, namespace_name);
}

void GenerateCcFile(
    const absl::string_view name, const absl::string_view namespace_name,
    const absl::string_view h_file, const absl::string_view cc_file,
    const absl::string_view roots,
    const google::protobuf::FileDescriptorSet& file_descriptor_set) {
  std::ofstream file;
  file.open(std::string(cc_file));
  QCHECK(file.is_open()) << "failed to open file: '" << cc_file << "'";
  // Include the header file.
  file << absl::Substitute(
      R"(
// This is a generated file, do not edit.
#include "$0"
)",
      h_file);

  // Include the proto header files.
  for (const google::protobuf::FileDescriptorProto& file_descriptor :
       file_descriptor_set.file()) {
    file << absl::Substitute(
        R"(
#include "$0.pb.h"
)",
        absl::StripSuffix(file_descriptor.name(), ".proto"));
  }

  // Generate the wrapper code.
  google::protobuf::DescriptorPool descriptor_pool;
  for (const google::protobuf::FileDescriptorProto& file_descriptor :
       file_descriptor_set.file()) {
    QCHECK(descriptor_pool.BuildFile(file_descriptor) != nullptr)
        << "failed to build file descriptor: '" << file_descriptor.name()
        << "'";
  }
  std::vector<const google::protobuf::Descriptor*> descriptors;
  for (const absl::string_view root :
       absl::StrSplit(roots, ',', absl::SkipEmpty())) {
    const auto* const descriptor = descriptor_pool.FindMessageTypeByName(root);
    QCHECK(descriptor != nullptr) << "proto not found: '" << root << "'";
    descriptors.push_back(descriptor);
  }

  file << absl::Substitute(
      R"(
#include <memory>
#include <string>
#include <vector>

#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "ortools/port/proto_utils.h"
#include "pybind11/pybind11.h"
#include "pybind11/stl.h"
#include "google/protobuf/repeated_field.h"
#include "google/protobuf/repeated_ptr_field.h"
#include "google/protobuf/text_format.h"

namespace $1::python {

namespace {
namespace py = pybind11;
}

void DefinePybindWrapperFor$0(pybind11::module& m) {
$2
}

}
)",
      name, namespace_name, GeneratePybindCode(descriptors));
}

void ParseAndGenerate(const absl::string_view name,
                      const absl::string_view namespace_name,
                      const absl::string_view roots,
                      const absl::string_view output_filebase,
                      const absl::string_view descriptor_set) {
  google::protobuf::FileDescriptorSet file_descriptor_set =
      LoadFileDescriptorSet(descriptor_set);

  const std::string h_file = absl::StrCat(output_filebase, ".h");
  const std::string cc_file = absl::StrCat(output_filebase, ".cc");

  GenerateHFile(name, namespace_name, h_file);

  // Generate the cc file.
  GenerateCcFile(name, namespace_name, h_file, cc_file, roots,
                 file_descriptor_set);
}

}  // namespace
}  // namespace operations_research::util::python

int main(int argc, char* argv[]) {
  InitGoogle(argv[0], &argc, &argv, true);
  operations_research::util::python::ParseAndGenerate(
      absl::GetFlag(FLAGS_name), absl::GetFlag(FLAGS_namespace_name),
      absl::GetFlag(FLAGS_roots), absl::GetFlag(FLAGS_output_filebase),
      absl::GetFlag(FLAGS_descriptor_set));
  return 0;
}
