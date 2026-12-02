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

#include "ortools/base/parse_test_proto.h"

#include "gtest/gtest.h"
#include "ortools/base/parse_test_proto_test_proto.pb.h"

namespace ortools_parse_test_proto_test {

namespace {

using ::google::protobuf::contrib::parse_proto::ParseTestProto;

struct TestProtoConsumer {
  explicit TestProtoConsumer(const TestProto& proto) : x(proto.x()) {}

  int x;
};

// Tests that ParseTestProto does not try to convert to a non-proto type.
TEST(ParseTestProtoTest, WorksWithNonDefaultConstructibleTypes) {
  const TestProtoConsumer a(ParseTestProto("x: 3"));
  EXPECT_EQ(a.x, 3);
}

}  // namespace

}  // namespace ortools_parse_test_proto_test
