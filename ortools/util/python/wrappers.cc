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

#include "ortools/util/python/wrappers.h"

#include <string>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/nullability.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/log/check.h"
#include "absl/log/die_if_null.h"
#include "absl/log/log.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_replace.h"
#include "absl/strings/string_view.h"
#include "absl/strings/substitute.h"
#include "absl/types/span.h"
#include "google/protobuf/descriptor.h"

namespace operations_research::util::python {

// A class that generates pybind11 code for a proto message.
class Generator {
 public:
  struct Context {
    static Context TopLevel(const google::protobuf::Descriptor& msg) {
      const std::string cpp_name = GetQualifiedCppName(msg);
      const std::string shared_name =
          absl::StrCat("std::shared_ptr<", cpp_name, ">");
      return {.cpp_name = cpp_name, .self_mutable_name = shared_name};
    }

    static Context Nested(const google::protobuf::Descriptor& msg) {
      const std::string cpp_name = GetQualifiedCppName(msg);
      return {.cpp_name = cpp_name,
              .self_mutable_name = absl::StrCat(cpp_name, "*")};
    }

    std::string cpp_name;
    std::string self_mutable_name;
  };

  explicit Generator(
      absl::Span<const google::protobuf::Descriptor* absl_nonnull const> roots,
      absl::Span<const google::protobuf::EnumDescriptor* absl_nonnull const>
          enums)
      : message_stack_(roots.begin(), roots.end()),
        enum_types_(enums.begin(), enums.end()) {
    // Pass 1: discover all reachable messages (parents before nested types),
    // enums, and repeated field container types.
    std::vector<const google::protobuf::Descriptor* absl_nonnull> messages;
    while (!message_stack_.empty()) {
      const google::protobuf::Descriptor* const msg = message_stack_.back();
      message_stack_.pop_back();
      if (!visited_messages_.insert(msg).second) continue;
      messages.push_back(msg);
      for (int i = 0; i < msg->field_count(); ++i) {
        const google::protobuf::FieldDescriptor& field =
            *ABSL_DIE_IF_NULL(msg->field(i));
        if (field.is_repeated()) {
          if (const google::protobuf::Descriptor* msg_type =
                  field.message_type()) {
            repeated_ptr_types_.insert(msg_type);
            message_stack_.push_back(msg_type);
          } else {
            repeated_scalar_types_.insert(GetCppType(field.cpp_type(), field));
          }
        } else if (const google::protobuf::Descriptor* msg_type =
                       field.message_type()) {
          message_stack_.push_back(msg_type);
        } else if (const google::protobuf::EnumDescriptor* enum_type =
                       field.enum_type()) {
          enum_types_.insert(enum_type);
        }
      }
      for (int i = 0; i < msg->nested_type_count(); ++i) {
        message_stack_.push_back(msg->nested_type(i));
      }
      for (int i = 0; i < msg->enum_type_count(); ++i) {
        enum_types_.insert(msg->enum_type(i));
      }
    }

    // Pass 2: register all py::class_ and py::enum_ types before attaching any
    // methods or properties so pybind11 resolves every Python type name in
    // generated docstrings and stubs.
    for (const google::protobuf::Descriptor* const msg : messages) {
      const bool is_top_level = absl::c_linear_search(roots, msg);
      current_context_ =
          is_top_level ? Context::TopLevel(*msg) : Context::Nested(*msg);
      CHECK(wrapper_id_.emplace(msg, wrapper_id_.size()).second)
          << "duplicate message: " << msg->full_name();
      if (is_top_level) {
        GenerateTopLevelMessageCls(*msg);
      } else {
        GenerateMessageCls(*msg);
      }
    }
    for (const google::protobuf::EnumDescriptor* pb_enum : enum_types_) {
      GenerateEnumDecl(*pb_enum);
    }
    int rep_ptr_idx = 0;
    for (const google::protobuf::Descriptor* msg : repeated_ptr_types_) {
      GenerateRepeatedPtrsCls(*msg, rep_ptr_idx++);
    }
    int rep_scalar_idx = 0;
    for (const absl::string_view scalar_type : repeated_scalar_types_) {
      GenerateRepeatedScalarCls(scalar_type, rep_scalar_idx++);
    }

    // Pass 3: attach methods, fields, and oneofs.
    for (const google::protobuf::Descriptor* const msg : messages) {
      const bool is_top_level = absl::c_linear_search(roots, msg);
      current_context_ =
          is_top_level ? Context::TopLevel(*msg) : Context::Nested(*msg);
      absl::StrAppend(&out_, "\n  ", GetWrapperName(msg));
      if (is_top_level) {
        GenerateTopLevelMessageAccessors();
      } else {
        GenerateMessageAccessors();
      }
      GenerateMessageFields(*msg);
      GenerateOneofs(*msg);
      absl::StrAppend(&out_, ";\n");
    }
    rep_ptr_idx = 0;
    for (const google::protobuf::Descriptor* msg : repeated_ptr_types_) {
      GenerateRepeatedPtrAccessors(*msg, rep_ptr_idx++);
    }
    rep_scalar_idx = 0;
    for (const absl::string_view scalar_type : repeated_scalar_types_) {
      GenerateRepeatedScalarAccessors(scalar_type, rep_scalar_idx++);
    }
  }

  std::string Result() && { return std::move(out_); }

 private:
  template <typename DescriptorT>
  static std::string GetQualifiedCppName(const DescriptorT& descriptor) {
    return absl::StrReplaceAll(descriptor.full_name(), {{".", "::"}});
  }

  template <typename DescriptorT>
  static std::string GetEscapedName(const DescriptorT& descriptor) {
    return absl::StrReplaceAll(descriptor.full_name(), {{".", "_"}});
  }

  static std::string GetCppType(
      const google::protobuf::FieldDescriptor::CppType cpp_type,
      const google::protobuf::FieldDescriptor& field) {
    switch (cpp_type) {
      case google::protobuf::FieldDescriptor::CPPTYPE_INT32:
        return "int32_t";
      case google::protobuf::FieldDescriptor::CPPTYPE_INT64:
        return "int64_t";
      case google::protobuf::FieldDescriptor::CPPTYPE_UINT32:
        return "uint32_t";
      case google::protobuf::FieldDescriptor::CPPTYPE_UINT64:
        return "uint64_t";
      case google::protobuf::FieldDescriptor::CPPTYPE_DOUBLE:
        return "double";
      case google::protobuf::FieldDescriptor::CPPTYPE_FLOAT:
        return "float";
      case google::protobuf::FieldDescriptor::CPPTYPE_BOOL:
        return "bool";
      case google::protobuf::FieldDescriptor::CPPTYPE_ENUM:
        return GetQualifiedCppName(*field.enum_type());
      case google::protobuf::FieldDescriptor::CPPTYPE_STRING:
        return "std::string";
      default:
        LOG(FATAL) << "Unsupported type: " << cpp_type;
    }
  }

  // Generates a pybind11 wrapper class declaration for a top-level message.
  void GenerateTopLevelMessageCls(const google::protobuf::Descriptor& msg) {
    absl::SubstituteAndAppend(
        &out_, "\n  auto $0 = py::class_<$1, std::shared_ptr<$1>>($2, \"$3\");",
        GetWrapperName(&msg), current_context_.cpp_name,
        GetWrapperName(msg.containing_type()), msg.name());
  }

  // Generates a pybind11 wrapper class declaration for a message.
  void GenerateMessageCls(const google::protobuf::Descriptor& msg) {
    std::string msg_name(msg.name());
    if (const google::protobuf::Descriptor* containing_type =
            msg.containing_type()) {
      msg_name = absl::StrCat(containing_type->name(), "_", msg_name);
    }
    absl::SubstituteAndAppend(&out_,
                              "\n  auto $0 = py::class_<$1>($2, \"$3\");",
                              GetWrapperName(&msg), current_context_.cpp_name,
                              GetWrapperName(msg.containing_type()), msg_name);
  }

  // Generates a pybind11 wrapper class declaration for a repeated ptr field.
  void GenerateRepeatedPtrsCls(const google::protobuf::Descriptor& msg,
                               int idx) {
    absl::SubstituteAndAppend(
        &out_,
        "\n  auto rep_ptr_$0 = "
        "py::class_<google::protobuf::RepeatedPtrField<$1>>(m, "
        "\"repeated_$2\");",
        idx, GetQualifiedCppName(msg), msg.name());
  }

  // Generates a pybind11 wrapper class declaration for a repeated scalar field.
  void GenerateRepeatedScalarCls(absl::string_view scalar_type, int idx) {
    if (scalar_type == "std::string") {
      absl::SubstituteAndAppend(
          &out_,
          "\n  auto rep_scalar_$0 = "
          "py::class_<google::protobuf::RepeatedPtrField<std::string>>(m, "
          "\"repeated_scalar_std_string\");",
          idx);
    } else {
      absl::SubstituteAndAppend(
          &out_,
          "\n  auto rep_scalar_$0 = "
          "py::class_<google::protobuf::RepeatedField<$1>>(m, "
          "\"repeated_scalar_$2\");",
          idx, scalar_type, absl::StrReplaceAll(scalar_type, {{"::", "_"}}));
    }
  }

  // Generates pybind11 wrapper accessors for a top-level message.
  void GenerateTopLevelMessageAccessors() {
    // Add constructor and utilities.
    absl::SubstituteAndAppend(&out_, R"(
    .def(py::init<>())
    .def("copy_from",
          [](std::shared_ptr<$0> self, std::shared_ptr<$0> other) {
            self->CopyFrom(*other);
          })
    .def("merge_from",
          [](std::shared_ptr<$0> self, std::shared_ptr<$0> other) {
            self->MergeFrom(*other);
          })
    .def("clear",
          [](std::shared_ptr<$0> self) {
            self->Clear();
          })
    .def("merge_text_format",
          [](std::shared_ptr<$0> self, const std::string& text) {
            return google::protobuf::TextFormat::MergeFromString(text, self.get());
          })
    .def("parse_text_format",
          [](std::shared_ptr<$0> self, const std::string& text) {
            return google::protobuf::TextFormat::ParseFromString(text, self.get());
          })
    .def("__copy__",
          [](std::shared_ptr<$0> self) {
            return self;
          })
    .def("__deepcopy__",
         [](std::shared_ptr<$0> self, py::object) {
            std::shared_ptr<$0> result = std::make_shared<$0>();
            result->CopyFrom(*self);
            return result;
          })
    .def("__str__",
          [](std::shared_ptr<$0> self) {
              return operations_research::ProtobufDebugString(*self);
          }))",
                              current_context_.cpp_name);
  }

  // Generates pybind11 wrapper accessors for a message.
  void GenerateMessageAccessors() {
    // Add constructor and utilities.
    absl::SubstituteAndAppend(&out_, R"(
    .def(py::init<>())
    .def("copy_from",
          []($0* self, const $0& other) { self->CopyFrom(other); })
    .def("merge_from",
          []($0* self, const $0& other) { self->MergeFrom(other); })
    .def("clear",
          []($0* self) { self->Clear(); })
    .def("merge_text_format",
          []($0* self, const std::string& text) {
            return google::protobuf::TextFormat::MergeFromString(text, self);
          })
    .def("parse_text_format",
          []($0* self, const std::string& text) {
            return google::protobuf::TextFormat::ParseFromString(text, self);
          })
    .def("__copy__",
          []($0 self) {
            return $0(self);
          })
    .def("__deepcopy__",
         []($0 self, py::object) {
            return $0(self);
          })
    .def("__str__",
          []($0 self) {
              return operations_research::ProtobufDebugString(self);
          }))",
                              current_context_.cpp_name);
  }

  // Generates a pybind11 wrapper class declaration for an enum.
  void GenerateEnumDecl(const google::protobuf::EnumDescriptor& pb_enum) {
    std::string enum_name(pb_enum.name());
    if (const google::protobuf::Descriptor* containing_type =
            pb_enum.containing_type();
        containing_type != nullptr && enum_name == "Value") {
      enum_name = absl::StrCat(containing_type->name(), "_", enum_name);
    }
    absl::SubstituteAndAppend(&out_, R"(
  py::enum_<$0>($1, "$2"))",
                              GetQualifiedCppName(pb_enum),
                              GetWrapperName(pb_enum.containing_type()),
                              enum_name);
    for (int i = 0; i < pb_enum.value_count(); ++i) {
      const google::protobuf::EnumValueDescriptor& value = *pb_enum.value(i);
      absl::SubstituteAndAppend(&out_, R"(
    .value("$0", $1))",
                                value.name(), GetQualifiedCppName(value));
    }
    absl::SubstituteAndAppend(&out_, R"(
    .export_values();)");
  }

  // Generates pybind11 wrapper accessors for a repeated ptr field.
  void GenerateRepeatedPtrAccessors(const google::protobuf::Descriptor& msg,
                                    int idx) {
    absl::SubstituteAndAppend(&out_, R"(
  rep_ptr_$1
    .def("add",
         [](google::protobuf::RepeatedPtrField<$0>* self) {
            return self->Add();
         },
         py::return_value_policy::reference, py::keep_alive<0, 1>())
    .def("append", [](google::protobuf::RepeatedPtrField<$0>* self, const $0& value) {
            *self->Add() = value;
    })
    .def("extend",
         [](google::protobuf::RepeatedPtrField<$0>* self, const std::vector<$0>& values) {
            for (const $0& value : values) {
                  *self->Add() = value;
            }
    })
    .def("clear", [](google::protobuf::RepeatedPtrField<$0>* self) {
            self->Clear();
          })
    .def("__len__", &google::protobuf::RepeatedPtrField<$0>::size)
    .def("__getitem__",
         [](google::protobuf::RepeatedPtrField<$0>* self, int index) {
            if (index < 0) index += self->size();
            if (index < 0 || index >= self->size()) {
              PyErr_SetString(PyExc_IndexError, "Index out of range");
              throw py::error_already_set();
            }
            return self->Mutable(index);
         },
         py::return_value_policy::reference, py::keep_alive<0, 1>());)",
                              GetQualifiedCppName(msg), idx);
  }

  // Generates pybind11 wrapper accessors for a repeated scalar field.
  void GenerateRepeatedScalarAccessors(absl::string_view scalar_type, int idx) {
    if (scalar_type == "std::string") {
      absl::SubstituteAndAppend(&out_, R"(
  rep_scalar_$0
    .def("append",
         [](google::protobuf::RepeatedPtrField<std::string>* self, std::string str) {
            self->Add(std::move(str));
          })
    .def("extend",
         [](google::protobuf::RepeatedPtrField<std::string>* self,
            const std::vector<std::string>& values) {
            self->Add(values.begin(), values.end());
          })
    .def("clear", [](google::protobuf::RepeatedPtrField<std::string>* self) {
            self->Clear();
          })
    .def("__len__", [](const google::protobuf::RepeatedPtrField<std::string>& self) {
            return self.size();
         })
    .def("__getitem__",
         [](const google::protobuf::RepeatedPtrField<std::string>& self, int index) {
            if (index < 0) index += self.size();
            if (index < 0 || index >= self.size()) {
              PyErr_SetString(PyExc_IndexError, "Index out of range");
              throw py::error_already_set();
            }

            return self.Get(index);
          },
         py::return_value_policy::copy)
    .def("__setitem__",
         [](google::protobuf::RepeatedPtrField<std::string>* self,
            int index, const std::string& value) {
            if (index < 0) index += self->size();
            if (index < 0 || index >= self->size()) {
              PyErr_SetString(PyExc_IndexError, "Index out of range");
              throw py::error_already_set();
            }
            self->at(index) = value;
        })
    .def("__str__", [](const google::protobuf::RepeatedPtrField<std::string>& self) {
            return absl::StrCat("[", absl::StrJoin(self, ", "), "]");
    });)",
                                idx);
    } else {
      absl::SubstituteAndAppend(&out_, R"(
  rep_scalar_$1
    .def("append", [](google::protobuf::RepeatedField<$0>* self, $0 value) {
          self->Add(value);
        })
    .def("extend", [](google::protobuf::RepeatedField<$0>* self,
                      const std::vector<$0>& values) {
          self->Add(values.begin(), values.end());
        })
    .def("clear", [](google::protobuf::RepeatedField<$0>* self) {
            self->Clear();
         })
    .def("__len__", [](const google::protobuf::RepeatedField<$0>& self) {
             return self.size();
         })
    .def("__getitem__", [](const google::protobuf::RepeatedField<$0>& self, int index) {
      if (index < 0) index += self.size();
      if (index < 0 || index >= self.size()) {
        PyErr_SetString(PyExc_IndexError, "Index out of range");
        throw py::error_already_set();
      }

      return self.Get(index);
    })
    .def("__setitem__", [](google::protobuf::RepeatedField<$0>* self, int index, $0 value) {
      if (index < 0) index += self->size();
      if (index < 0 || index >= self->size()) {
        PyErr_SetString(PyExc_IndexError, "Index out of range");
        throw py::error_already_set();
      }
      self->Set(index, value);
    })
    .def("__str__", [](const google::protobuf::RepeatedField<$0>& self) {
            return absl::StrCat("[", absl::StrJoin(self, ", "), "]");
    });)",
                                scalar_type, idx);
    }
  }

  void GenerateRepeatedField(const google::protobuf::FieldDescriptor& field) {
    const google::protobuf::Descriptor* msg_type = field.message_type();
    if (msg_type != nullptr) {
      // Repeated message.
      absl::SubstituteAndAppend(
          &out_, R"(
    .def_property_readonly(
        "$0",
        []($1 self) { return self->mutable_$2(); },
        py::return_value_policy::reference_internal))",
          field.name(), current_context_.self_mutable_name, field.name());
    } else {
      // Repeated scalar field.
      absl::SubstituteAndAppend(&out_, R"(
    .def_property_readonly(
        "$0",
        []($1 self) { return self->mutable_$0(); },
        py::return_value_policy::reference_internal))",
                                field.name(),
                                current_context_.self_mutable_name);
    }
  }

  void GenerateSingularField(const google::protobuf::FieldDescriptor& field) {
    if (const google::protobuf::Descriptor* msg_type = field.message_type()) {
      // Singular message.
      absl::SubstituteAndAppend(&out_, R"(
    .def_property(
        "$0",
        []($1 self) { return self->mutable_$0(); },
        []($1 self, $2 arg) { *self->mutable_$0() = arg; },
        py::return_value_policy::reference_internal)
    .def("clear_$0", []($1 self) { self->clear_$0(); })
    .def("has_$0", []($1 self) { return self->has_$0(); }))",
                                field.name(),
                                current_context_.self_mutable_name,
                                GetQualifiedCppName(*msg_type));
    } else {
      // Singular scalar (int, string, ...).
      absl::SubstituteAndAppend(&out_, R"(
    .def_property(
        "$0",
        []($1 msg) { return msg->$0(); },
        []($1 msg, $2 arg) { return msg->set_$0(arg); })
    .def("clear_$0", []($1 self) { self->clear_$0(); }))",
                                field.name(),
                                current_context_.self_mutable_name,
                                GetCppType(field.cpp_type(), field));
    }
  }

  // Generates definitions for accessing fields of a message.
  void GenerateMessageFields(const google::protobuf::Descriptor& msg) {
    for (int i = 0; i < msg.field_count(); ++i) {
      const google::protobuf::FieldDescriptor& field =
          *ABSL_DIE_IF_NULL(msg.field(i));
      if (field.is_repeated()) {
        GenerateRepeatedField(field);
      } else {
        GenerateSingularField(field);
      }
    }
  }

  void GenerateOneofs(const google::protobuf::Descriptor& msg) {
    for (int i = 0; i < msg.oneof_decl_count(); ++i) {
      const google::protobuf::OneofDescriptor& oneof =
          *ABSL_DIE_IF_NULL(msg.oneof_decl(i));
      absl::SubstituteAndAppend(&out_,
                                R"(
    .def("clear_$0", []($1 self) { self->clear_$0(); }))",
                                oneof.name(),
                                current_context_.self_mutable_name);
    }
  }

  // Returns the wrapper name for a message (or "m" if `msg` is null).
  // Dies if the scope is not found.
  std::string GetWrapperName(const google::protobuf::Descriptor* msg) {
    const auto it = wrapper_id_.find(msg);
    CHECK(it != wrapper_id_.end())
        << "wrapper id not found: " << msg->full_name();
    if (msg == nullptr) return "m";
    return absl::StrCat("gen_", it->second);
  }

  // This identifies the pybind11 wrapper variable for a `_class` declaration in
  // the generated code. These are used to generate enums in the correct
  // scope.
  static constexpr int kNoScope = 0;
  absl::flat_hash_map<const google::protobuf::Descriptor*, int> wrapper_id_ = {
      {nullptr, kNoScope}};

  // Output buffer.
  std::string out_;

  // Our DFS stack.
  std::vector<const google::protobuf::Descriptor* absl_nonnull> message_stack_;
  absl::flat_hash_set<const google::protobuf::Descriptor* absl_nonnull>
      visited_messages_;

  // A list of enum wrappers to generate.
  absl::flat_hash_set<const google::protobuf::EnumDescriptor* absl_nonnull>
      enum_types_;
  // A list of repeated ptr wrappers to generate.
  absl::flat_hash_set<const google::protobuf::Descriptor* absl_nonnull>
      repeated_ptr_types_;
  // A list of repeated scalar wrappers to generate.
  absl::flat_hash_set<std::string> repeated_scalar_types_;

  // Context for the current message being generated.
  Context current_context_;
};

std::string GeneratePybindCode(
    absl::Span<const google::protobuf::Descriptor* absl_nonnull const> roots,
    absl::Span<const google::protobuf::EnumDescriptor* absl_nonnull const>
        enums) {
  return Generator(roots, enums).Result();
}

}  // namespace operations_research::util::python
