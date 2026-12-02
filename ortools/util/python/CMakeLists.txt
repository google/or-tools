# Copyright 2010-2025 Google LLC
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

pybind11_add_module(piecewise_linear_function_pybind11 MODULE piecewise_linear_function.cc)
set_target_properties(piecewise_linear_function_pybind11 PROPERTIES
  LIBRARY_OUTPUT_NAME "piecewise_linear_function")
# note: macOS is APPLE and also UNIX !
if(APPLE)
  set_target_properties(piecewise_linear_function_pybind11 PROPERTIES
    SUFFIX ".so"
    INSTALL_RPATH "@loader_path;@loader_path/../../../${PYTHON_PROJECT}/.libs")
elseif(UNIX)
  set_target_properties(piecewise_linear_function_pybind11 PROPERTIES
    INSTALL_RPATH "$ORIGIN:$ORIGIN/../../../${PYTHON_PROJECT}/.libs")
endif()
target_link_libraries(piecewise_linear_function_pybind11 PRIVATE ${PROJECT_NAMESPACE}::ortools)
add_library(${PROJECT_NAMESPACE}::piecewise_linear_function_pybind11 ALIAS piecewise_linear_function_pybind11)

pybind11_add_module(sorted_interval_list_pybind11 MODULE sorted_interval_list.cc)
set_target_properties(sorted_interval_list_pybind11 PROPERTIES
  LIBRARY_OUTPUT_NAME "sorted_interval_list")
# note: macOS is APPLE and also UNIX !
if(APPLE)
  set_target_properties(sorted_interval_list_pybind11 PROPERTIES
    SUFFIX ".so"
    INSTALL_RPATH "@loader_path;@loader_path/../../../${PYTHON_PROJECT}/.libs")
elseif(UNIX)
  set_target_properties(sorted_interval_list_pybind11 PROPERTIES
    INSTALL_RPATH "$ORIGIN:$ORIGIN/../../../${PYTHON_PROJECT}/.libs")
endif()
target_link_libraries(sorted_interval_list_pybind11 PRIVATE ${PROJECT_NAMESPACE}::ortools)
add_library(${PROJECT_NAMESPACE}::sorted_interval_list_pybind11 ALIAS sorted_interval_list_pybind11)

add_library(py_solve_interrupter OBJECT
  "py_solve_interrupter.h"
  "py_solve_interrupter.cc")
set_target_properties(py_solve_interrupter PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(py_solve_interrupter PUBLIC
  $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}>
  $<BUILD_INTERFACE:${PROJECT_BINARY_DIR}>)
target_link_libraries(py_solve_interrupter PRIVATE absl::base)

pybind11_add_module(solve_interrupter_pybind11 MODULE pybind_solve_interrupter.cc)
target_sources(solve_interrupter_pybind11 PRIVATE
  $<TARGET_OBJECTS:py_solve_interrupter>)
set_target_properties(solve_interrupter_pybind11 PROPERTIES
  LIBRARY_OUTPUT_NAME "pybind_solve_interrupter")
# note: macOS is APPLE and also UNIX !
if(APPLE)
  set_target_properties(solve_interrupter_pybind11 PROPERTIES
    SUFFIX ".so"
    INSTALL_RPATH "@loader_path;@loader_path/../../../${PYTHON_PROJECT}/.libs")
elseif(UNIX)
  set_target_properties(solve_interrupter_pybind11 PROPERTIES
    INSTALL_RPATH "$ORIGIN:$ORIGIN/../../../${PYTHON_PROJECT}/.libs")
endif()
target_link_libraries(solve_interrupter_pybind11 PRIVATE ${PROJECT_NAMESPACE}::ortools)
add_library(${PROJECT_NAMESPACE}::solve_interrupter_pybind11 ALIAS solve_interrupter_pybind11)

set(WRAPPERS_NAME util_python_wrappers)

add_library(${WRAPPERS_NAME} OBJECT wrappers.h wrappers.cc)
set_target_properties(${WRAPPERS_NAME} PROPERTIES
  POSITION_INDEPENDENT_CODE ON)
target_include_directories(${WRAPPERS_NAME} PUBLIC
  ${PROJECT_SOURCE_DIR}
  ${PROJECT_BINARY_DIR})
target_link_libraries(${WRAPPERS_NAME} PUBLIC
  absl::algorithm_container
  absl::check
  absl::die_if_null
  absl::flat_hash_map
  absl::flat_hash_set
  absl::log
  absl::memory
  absl::nullability
  absl::span
  absl::str_format
  absl::strings
  absl::synchronization
  protobuf::libprotobuf)
add_library(${PROJECT_NAMESPACE}::${WRAPPERS_NAME} ALIAS ${WRAPPERS_NAME})

# gen_proto_pybind11 code generator.
add_executable(gen_proto_pybind11 gen_proto_pybind11.cc)
target_include_directories(gen_proto_pybind11 PRIVATE
  ${PROJECT_SOURCE_DIR}
  ${PROJECT_BINARY_DIR})
target_compile_features(gen_proto_pybind11 PRIVATE cxx_std_20)
target_link_libraries(gen_proto_pybind11 PRIVATE
  absl::check
  absl::flags
  absl::flags_parse
  absl::flags_usage
  absl::log_initialize
  absl::strings
  protobuf::libprotobuf
  ${PROJECT_NAMESPACE}::util_python_wrappers)

include(GNUInstallDirs)
if(APPLE)
  set_target_properties(gen_proto_pybind11 PROPERTIES INSTALL_RPATH
    "@loader_path/../${CMAKE_INSTALL_LIBDIR};@loader_path")
elseif(UNIX)
  cmake_path(RELATIVE_PATH CMAKE_INSTALL_FULL_LIBDIR
             BASE_DIRECTORY ${CMAKE_INSTALL_FULL_BINDIR}
             OUTPUT_VARIABLE libdir_relative_path)
  set_target_properties(gen_proto_pybind11 PROPERTIES
                        INSTALL_RPATH "$ORIGIN/${libdir_relative_path}")
endif()

install(TARGETS gen_proto_pybind11)

if(BUILD_PYTHON_TESTING)
  add_library(py_solve_interrupter_testing OBJECT
    "py_solve_interrupter_testing.cc")
  set_target_properties(py_solve_interrupter_testing PROPERTIES POSITION_INDEPENDENT_CODE ON)
  target_include_directories(py_solve_interrupter_testing PUBLIC
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}>
    $<BUILD_INTERFACE:${PROJECT_BINARY_DIR}>)
  target_link_libraries(py_solve_interrupter_testing PRIVATE absl::base)

  pybind11_add_module(solve_interrupter_testing_pybind11 MODULE
    pybind_solve_interrupter_testing.cc)
  target_sources(solve_interrupter_testing_pybind11 PRIVATE
    $<TARGET_OBJECTS:py_solve_interrupter_testing>
  )
  set_target_properties(solve_interrupter_testing_pybind11 PROPERTIES
    LIBRARY_OUTPUT_NAME "pybind_solve_interrupter_testing")
  # note: macOS is APPLE and also UNIX !
  if(APPLE)
    set_target_properties(solve_interrupter_testing_pybind11 PROPERTIES
      SUFFIX ".so"
      INSTALL_RPATH "@loader_path;@loader_path/../../../${PYTHON_PROJECT}/.libs")
  elseif(UNIX)
    set_target_properties(solve_interrupter_testing_pybind11 PROPERTIES
      INSTALL_RPATH "$ORIGIN:$ORIGIN/../../../${PYTHON_PROJECT}/.libs")
  endif()
  target_link_libraries(solve_interrupter_testing_pybind11 PRIVATE ${PROJECT_NAMESPACE}::ortools)

  set(WRAPPERS_TEST_MESSAGE_PROTO
    ortools/util/testdata/wrappers_test_message.proto)
  set(WRAPPERS_TEST_MESSAGE_DESCRIPTOR_SET
    ${CMAKE_CURRENT_BINARY_DIR}/wrappers_test_message_proto-descriptor-set.proto.bin)
  add_custom_command(
    OUTPUT ${WRAPPERS_TEST_MESSAGE_DESCRIPTOR_SET}
    COMMAND ${PROTOC_PRG}
      "--proto_path=${PROJECT_SOURCE_DIR}"
      ${PROTO_DIRS}
      "--descriptor_set_out=${WRAPPERS_TEST_MESSAGE_DESCRIPTOR_SET}"
      ${WRAPPERS_TEST_MESSAGE_PROTO}
    DEPENDS
      ${PROJECT_SOURCE_DIR}/${WRAPPERS_TEST_MESSAGE_PROTO}
      ${PROTOC_PRG}
    COMMENT "Generate proto descriptor set for ${WRAPPERS_TEST_MESSAGE_PROTO}"
    VERBATIM)

  set(PYBIND_WRAPPERS_TEST_MESSAGE_H
    ${CMAKE_CURRENT_BINARY_DIR}/pybind_wrappers_test_message.h)
  set(PYBIND_WRAPPERS_TEST_MESSAGE_CC
    ${CMAKE_CURRENT_BINARY_DIR}/pybind_wrappers_test_message.cc)
  add_custom_command(
    OUTPUT
      ${PYBIND_WRAPPERS_TEST_MESSAGE_H}
      ${PYBIND_WRAPPERS_TEST_MESSAGE_CC}
    COMMAND gen_proto_pybind11
      --name=WrappersTestMessage
      --namespace_name=operations_research::util
      --roots=operations_research.util.WrappersTestMessage
      --descriptor_set=${WRAPPERS_TEST_MESSAGE_DESCRIPTOR_SET}
      --output_filebase=${CMAKE_CURRENT_BINARY_DIR}/pybind_wrappers_test_message
    DEPENDS
      gen_proto_pybind11
      ${WRAPPERS_TEST_MESSAGE_DESCRIPTOR_SET}
    COMMENT "Generate C++ pybind_wrappers_test_message.{h,cc}"
    VERBATIM)

  if(TARGET ${PROJECT_NAMESPACE}::ortools_test_proto)
    set(WRAPPERS_TEST_MESSAGE_CC_PROTO ${PROJECT_NAMESPACE}::ortools_test_proto)
    set(WRAPPERS_TEST_MESSAGE_PB_H "")
  else()
    set(WRAPPERS_TEST_MESSAGE_PB_H
      ${CMAKE_CURRENT_BINARY_DIR}/ortools/util/testdata/wrappers_test_message.pb.h)
    set(WRAPPERS_TEST_MESSAGE_PB_CC
      ${CMAKE_CURRENT_BINARY_DIR}/ortools/util/testdata/wrappers_test_message.pb.cc)
    add_custom_command(
      OUTPUT ${WRAPPERS_TEST_MESSAGE_PB_CC} ${WRAPPERS_TEST_MESSAGE_PB_H}
      COMMAND ${PROTOC_PRG}
        "--proto_path=${PROJECT_SOURCE_DIR}"
        ${PROTO_DIRS}
        "--cpp_out=${CMAKE_CURRENT_BINARY_DIR}"
        ${WRAPPERS_TEST_MESSAGE_PROTO}
      DEPENDS
        ${PROJECT_SOURCE_DIR}/${WRAPPERS_TEST_MESSAGE_PROTO}
        ${PROTOC_PRG}
      COMMENT "Generate C++ protocol buffer for ${WRAPPERS_TEST_MESSAGE_PROTO}"
      VERBATIM)
    add_library(wrappers_test_message_cc_proto OBJECT
      ${WRAPPERS_TEST_MESSAGE_PB_CC}
      ${WRAPPERS_TEST_MESSAGE_PB_H})
    set_target_properties(wrappers_test_message_cc_proto PROPERTIES
      POSITION_INDEPENDENT_CODE ON)
    target_include_directories(wrappers_test_message_cc_proto PUBLIC
      ${CMAKE_CURRENT_BINARY_DIR})
    target_link_libraries(wrappers_test_message_cc_proto PUBLIC
      protobuf::libprotobuf)
    set(WRAPPERS_TEST_MESSAGE_CC_PROTO wrappers_test_message_cc_proto)
  endif()

  add_library(pybind_wrappers_test_message OBJECT
    ${PYBIND_WRAPPERS_TEST_MESSAGE_CC}
    ${PYBIND_WRAPPERS_TEST_MESSAGE_H}
    ${WRAPPERS_TEST_MESSAGE_PB_H})
  set_target_properties(pybind_wrappers_test_message PROPERTIES
    POSITION_INDEPENDENT_CODE ON)
  target_include_directories(pybind_wrappers_test_message PUBLIC
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}>
    $<BUILD_INTERFACE:${PROJECT_BINARY_DIR}>)
  target_link_libraries(pybind_wrappers_test_message PRIVATE
    ${PROJECT_NAMESPACE}::ortools
    ${WRAPPERS_TEST_MESSAGE_CC_PROTO}
    absl::strings
    protobuf::libprotobuf
    pybind11::module)

  pybind11_add_module(wrappers_test_message_extension_pybind11 MODULE
    wrappers_test_message_extension.cc
    ${PYBIND_WRAPPERS_TEST_MESSAGE_H})
  target_sources(wrappers_test_message_extension_pybind11 PRIVATE
    $<TARGET_OBJECTS:pybind_wrappers_test_message>)
  set_target_properties(wrappers_test_message_extension_pybind11 PROPERTIES
    LIBRARY_OUTPUT_NAME "wrappers_test_message_extension")
  # note: macOS is APPLE and also UNIX !
  if(APPLE)
    set_target_properties(wrappers_test_message_extension_pybind11 PROPERTIES
      SUFFIX ".so"
      INSTALL_RPATH "@loader_path;@loader_path/../../../${PYTHON_PROJECT}/.libs")
  elseif(UNIX)
    set_target_properties(wrappers_test_message_extension_pybind11 PROPERTIES
      INSTALL_RPATH "$ORIGIN:$ORIGIN/../../../${PYTHON_PROJECT}/.libs")
  endif()
  target_link_libraries(wrappers_test_message_extension_pybind11 PRIVATE
    ${PROJECT_NAMESPACE}::ortools
    ${WRAPPERS_TEST_MESSAGE_CC_PROTO}
    protobuf::libprotobuf)

  file(GLOB PYTHON_SRCS "*_test.py")
  list(REMOVE_ITEM PYTHON_SRCS
    ${CMAKE_CURRENT_SOURCE_DIR}/wrappers_test_message_test.py)
  foreach(FILE_NAME IN LISTS PYTHON_SRCS)
    add_python_test(FILE_NAME ${FILE_NAME})
  endforeach()
endif()
