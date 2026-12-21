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

// A binary that generates the Java SWIG wrapper code for a proto.
// When invoked with `--module_name=foo --roots=a.b.Bar,a.b.Baz
// --descriptor_set=path/to/descriptor_set --output_file=path/to/file.swig`,
// it writes the generated SWIG interface file to `--output_file`.

#include <fstream>
#include <ios>
#include <sstream>
#include <string>
#include <vector>

#include "absl/flags/flag.h"
#include "absl/log/check.h"
#include "absl/strings/str_split.h"
#include "absl/strings/string_view.h"
#include "absl/strings/strip.h"
#include "absl/strings/substitute.h"
#include "google/protobuf/descriptor.h"
#include "google/protobuf/descriptor.pb.h"
#include "ortools/base/init_google.h"
#include "ortools/util/java/wrappers.h"

ABSL_FLAG(std::string, module_name, "", "The name of the SWIG module.");
ABSL_FLAG(bool, directors, false, "Whether to enable SWIG directors.");
ABSL_FLAG(bool, public_javabody, false,
          "Whether to emit a public javabody typemap (public constructor and "
          "getCPtr).");
ABSL_FLAG(std::string, roots, "",
          "The root protos to generate the wrapper code for.");
ABSL_FLAG(std::string, enums, "",
          "The top-level enums to generate the wrapper code for.");
ABSL_FLAG(std::string, output_file, "", "The output .swig file.");
ABSL_FLAG(std::string, descriptor_set, "",
          "The descriptor set where the roots are located.");

namespace operations_research::util::java {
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

void GenerateSwigFile(
    const absl::string_view module_name, const bool directors,
    const bool public_javabody, const absl::string_view output_file,
    const absl::string_view roots, const absl::string_view enums,
    const google::protobuf::FileDescriptorSet& file_descriptor_set) {
  std::ofstream file;
  file.open(std::string(output_file));
  QCHECK(file.is_open()) << "failed to open file: '" << output_file << "'";

  file << absl::Substitute(
      R"(
// This is a generated file, do not edit.
%module$0 $1
)",
      directors ? "(directors=\"1\")" : "", module_name);

  if (public_javabody) {
    file << R"(
%typemap(javabody) SWIGTYPE %{
  private transient long swigCPtr;
  protected transient boolean swigCMemOwn;

  public $javaclassname(long cPtr, boolean cMemoryOwn) {
    swigCMemOwn = cMemoryOwn;
    swigCPtr = cPtr;
  }

  public static long getCPtr($javaclassname obj) {
    return (obj == null) ? 0 : obj.swigCPtr;
  }
%}
)";
  }

  file << R"(
%{
#include "ortools/port/proto_utils.h"
)";

  // Include the proto header files.
  for (const google::protobuf::FileDescriptorProto& file_descriptor :
       file_descriptor_set.file()) {
    file << absl::Substitute(
        R"(#include "$0.pb.h"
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
  std::vector<const google::protobuf::EnumDescriptor*> enum_descriptors;
  for (const absl::string_view enum_name :
       absl::StrSplit(enums, ',', absl::SkipEmpty())) {
    const auto* const enum_descriptor =
        descriptor_pool.FindEnumTypeByName(enum_name);
    QCHECK(enum_descriptor != nullptr)
        << "enum not found: '" << enum_name << "'";
    enum_descriptors.push_back(enum_descriptor);
  }

  file << R"(%}

%include "ortools/base/base.i"

)";
  file << GenerateJavaSwigCode(descriptors, enum_descriptors);
}

void ParseAndGenerate(const absl::string_view module_name, const bool directors,
                      const bool public_javabody, const absl::string_view roots,
                      const absl::string_view enums,
                      const absl::string_view output_file,
                      const absl::string_view descriptor_set) {
  google::protobuf::FileDescriptorSet file_descriptor_set =
      LoadFileDescriptorSet(descriptor_set);
  GenerateSwigFile(module_name, directors, public_javabody, output_file, roots,
                   enums, file_descriptor_set);
}

}  // namespace
}  // namespace operations_research::util::java

int main(int argc, char* argv[]) {
  InitGoogle(argv[0], &argc, &argv, true);
  operations_research::util::java::ParseAndGenerate(
      absl::GetFlag(FLAGS_module_name), absl::GetFlag(FLAGS_directors),
      absl::GetFlag(FLAGS_public_javabody), absl::GetFlag(FLAGS_roots),
      absl::GetFlag(FLAGS_enums), absl::GetFlag(FLAGS_output_file),
      absl::GetFlag(FLAGS_descriptor_set));
  return 0;
}
