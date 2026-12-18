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

ortools_pybind_proto_library(
  NAME pybind_cp_model_proto
  OUTPUT_BASE ${CMAKE_CURRENT_BINARY_DIR}/pybind_cp_model_proto
  PROTO ortools/sat/cp_model.proto
  TOOL gen_proto_pybind11
  WRAPPER_NAME CpModelProto
  NAMESPACE operations_research::sat
  ROOTS
    operations_research.sat.CpModelProto
    operations_research.sat.CpSolverResponse
  LINK_LIBRARIES
    ${PROJECT_NAMESPACE}::ortools
    absl::strings
    protobuf::libprotobuf
    pybind11::module)

ortools_pybind_proto_library(
  NAME pybind_sat_parameters_proto
  OUTPUT_BASE ${CMAKE_CURRENT_BINARY_DIR}/pybind_sat_parameters_proto
  PROTO ortools/sat/sat_parameters.proto
  TOOL gen_proto_pybind11
  WRAPPER_NAME SatParameters
  NAMESPACE operations_research::sat
  ROOTS
    operations_research.sat.SatParameters
  LINK_LIBRARIES
    ${PROJECT_NAMESPACE}::ortools
    absl::strings
    protobuf::libprotobuf
    pybind11::module)

# Linear Expression doc
add_library(linear_expr_doc INTERFACE)
target_include_directories(linear_expr_doc INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})

add_library(pybind_constraint OBJECT pybind_constraint.h pybind_constraint.cc)
set_target_properties(pybind_constraint PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(pybind_constraint PUBLIC
  $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}>
  $<BUILD_INTERFACE:${PROJECT_BINARY_DIR}>)
target_link_libraries(pybind_constraint PRIVATE
  ${PROJECT_NAMESPACE}::ortools
  absl::strings
  pybind11::module)

add_library(pybind11_linearexpr OBJECT pybind_linearexpr.h pybind_linearexpr.cc)
set_target_properties(pybind11_linearexpr PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(pybind11_linearexpr PUBLIC
  $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}>
  $<BUILD_INTERFACE:${PROJECT_BINARY_DIR}>)
target_link_libraries(pybind11_linearexpr PRIVATE
  ${PROJECT_NAMESPACE}::ortools
  linear_expr_doc
  absl::strings
  pybind11::module)

add_library(pybind11_solver OBJECT pybind_solver.h pybind_solver.cc)
set_target_properties(pybind11_solver PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(pybind11_solver PUBLIC
  $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}>
  $<BUILD_INTERFACE:${PROJECT_BINARY_DIR}>)
target_link_libraries(pybind11_solver PRIVATE
  ${PROJECT_NAMESPACE}::ortools
  absl::strings
  pybind11::module)

pybind11_add_module(cp_model_helper_pybind11 MODULE cp_model_helper.cc)
add_dependencies(cp_model_helper_pybind11
  pybind_cp_model_proto_gen
  pybind_sat_parameters_proto_gen)
target_sources(cp_model_helper_pybind11 PRIVATE
  $<TARGET_OBJECTS:pybind_constraint>
  $<TARGET_OBJECTS:pybind11_linearexpr>
  $<TARGET_OBJECTS:pybind11_solver>
)
set_target_properties(cp_model_helper_pybind11 PROPERTIES
  LIBRARY_OUTPUT_NAME "cp_model_helper")

# note: macOS is APPLE and also UNIX !
if(APPLE)
  set_target_properties(cp_model_helper_pybind11 PROPERTIES
    SUFFIX ".so"
    INSTALL_RPATH "@loader_path;@loader_path/../../../${PYTHON_PROJECT}/.libs")
elseif(UNIX)
  set_target_properties(cp_model_helper_pybind11 PROPERTIES
    INSTALL_RPATH "$ORIGIN:$ORIGIN/../../../${PYTHON_PROJECT}/.libs")
endif()
target_link_libraries(cp_model_helper_pybind11 PRIVATE
  ${PROJECT_NAMESPACE}::ortools
  pybind_cp_model_proto
  pybind_sat_parameters_proto
  protobuf::libprotobuf
  )

target_include_directories(cp_model_helper_pybind11 PRIVATE ${protobuf_SOURCE_DIR})
add_library(${PROJECT_NAMESPACE}::cp_model_helper_pybind11 ALIAS cp_model_helper_pybind11)

if(BUILD_PYTHON_TESTING)
  file(GLOB PYTHON_SRCS "*_test.py")
  foreach(FILE_NAME IN LISTS PYTHON_SRCS)
    add_python_test(FILE_NAME ${FILE_NAME})
  endforeach()
endif()
