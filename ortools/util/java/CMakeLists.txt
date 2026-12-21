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

# Wrappers
add_library(util_java_wrappers OBJECT wrappers.h wrappers.cc)
set_target_properties(util_java_wrappers PROPERTIES
  POSITION_INDEPENDENT_CODE ON)
target_include_directories(util_java_wrappers PUBLIC
  ${PROJECT_SOURCE_DIR}
  ${PROJECT_BINARY_DIR})
target_link_libraries(util_java_wrappers PUBLIC
  absl::die_if_null
  absl::flat_hash_set
  absl::log
  absl::memory
  absl::nullability
  absl::span
  absl::str_format
  absl::strings
  absl::synchronization
  protobuf::libprotobuf)
add_library(${PROJECT_NAMESPACE}::util_java_wrappers ALIAS util_java_wrappers)

# gen_proto_java_swig code generator.
add_executable(gen_proto_java_swig gen_proto_java_swig.cc)
target_include_directories(gen_proto_java_swig PRIVATE
  ${PROJECT_SOURCE_DIR}
  ${PROJECT_BINARY_DIR})
target_compile_features(gen_proto_java_swig PRIVATE cxx_std_20)
target_link_libraries(gen_proto_java_swig PRIVATE
  absl::check
  absl::flags
  absl::flags_parse
  absl::flags_usage
  absl::log_initialize
  absl::strings
  protobuf::libprotobuf
  ${PROJECT_NAMESPACE}::util_java_wrappers)

include(GNUInstallDirs)
if(APPLE)
  set_target_properties(gen_proto_java_swig PROPERTIES INSTALL_RPATH
    "@loader_path/../${CMAKE_INSTALL_LIBDIR};@loader_path")
elseif(UNIX)
  cmake_path(RELATIVE_PATH CMAKE_INSTALL_FULL_LIBDIR
             BASE_DIRECTORY ${CMAKE_INSTALL_FULL_BINDIR}
             OUTPUT_VARIABLE libdir_relative_path)
  set_target_properties(gen_proto_java_swig PROPERTIES
                        INSTALL_RPATH "$ORIGIN/${libdir_relative_path}")
endif()

install(TARGETS gen_proto_java_swig)

# Sorted Interval List
set_property(SOURCE sorted_interval_list.swig PROPERTY CPLUSPLUS ON)
set_property(SOURCE sorted_interval_list.swig PROPERTY SWIG_MODULE_NAME sorted_interval_list)
set_property(SOURCE sorted_interval_list.swig PROPERTY COMPILE_DEFINITIONS
  ${OR_TOOLS_COMPILE_DEFINITIONS})
set_property(SOURCE sorted_interval_list.swig PROPERTY COMPILE_OPTIONS
  -package ${JAVA_PACKAGE}.util)
swig_add_library(jni_sorted_interval_list
  TYPE OBJECT
  LANGUAGE java
  OUTPUT_DIR ${JAVA_PROJECT_DIR}/${JAVA_SRC_PATH}/util
  SOURCES sorted_interval_list.swig)

target_include_directories(jni_sorted_interval_list PRIVATE ${JNI_INCLUDE_DIRS})
set_target_properties(jni_sorted_interval_list PROPERTIES
  SWIG_USE_TARGET_INCLUDE_DIRECTORIES ON
  POSITION_INDEPENDENT_CODE ON)
target_link_libraries(jni_sorted_interval_list PRIVATE ortools::ortools)

# Java Swig Solve Interrupter
set_property(SOURCE java_swig_solve_interrupter.swig PROPERTY CPLUSPLUS ON)
set_property(SOURCE java_swig_solve_interrupter.swig PROPERTY SWIG_MODULE_NAME solve_interrupter)
set_property(SOURCE java_swig_solve_interrupter.swig PROPERTY COMPILE_DEFINITIONS
  ${OR_TOOLS_COMPILE_DEFINITIONS})
set_property(SOURCE java_swig_solve_interrupter.swig PROPERTY COMPILE_OPTIONS
  -package ${JAVA_PACKAGE}.util)
swig_add_library(jni_java_swig_solve_interrupter
  TYPE OBJECT
  LANGUAGE java
  OUTPUT_DIR ${JAVA_PROJECT_DIR}/${JAVA_SRC_PATH}/util
  SOURCES java_swig_solve_interrupter.swig)

target_include_directories(jni_java_swig_solve_interrupter PRIVATE ${JNI_INCLUDE_DIRS})
set_target_properties(jni_java_swig_solve_interrupter PROPERTIES
  SWIG_USE_TARGET_INCLUDE_DIRECTORIES ON
  POSITION_INDEPENDENT_CODE ON)
target_link_libraries(jni_java_swig_solve_interrupter PRIVATE ortools::ortools)

# JNI Helper
add_library(util_java_jni_helper OBJECT jni_helper.h jni_helper.cc)
set_target_properties(util_java_jni_helper PROPERTIES
  POSITION_INDEPENDENT_CODE ON)
target_include_directories(util_java_jni_helper PUBLIC
  ${PROJECT_SOURCE_DIR}
  ${PROJECT_BINARY_DIR})
target_link_libraries(util_java_jni_helper PRIVATE JNI::JNI JNI::JVM)
add_library(${PROJECT_NAMESPACE}::util_java_jni_helper ALIAS util_java_jni_helper)


if(BUILD_JAVA_TESTING)
  # TODO: need to generate the wrappers_test_message.swig

  file(GLOB JAVA_SRCS "*Test.java")
  list(FILTER JAVA_SRCS EXCLUDE REGEX ".*/WrappersTestMessageTest.java")
  foreach(FILE_NAME IN LISTS JAVA_SRCS)
    add_java_test(FILE_NAME ${FILE_NAME})
  endforeach()
endif()
