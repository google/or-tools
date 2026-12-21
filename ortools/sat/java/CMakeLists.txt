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

# SWIG generator
set(CP_MODEL_PROTO ortools/sat/cp_model.proto)
set(CP_MODEL_DESCRIPTOR_SET
  ${CMAKE_CURRENT_BINARY_DIR}/cp_model_proto-descriptor-set.proto.bin)
add_custom_command(
  OUTPUT ${CP_MODEL_DESCRIPTOR_SET}
  COMMAND ${PROTOC_PRG}
    "--proto_path=${PROJECT_SOURCE_DIR}"
    ${PROTO_DIRS}
    "--descriptor_set_out=${CP_MODEL_DESCRIPTOR_SET}"
    ${CP_MODEL_PROTO}
  DEPENDS
    ${PROJECT_SOURCE_DIR}/${CP_MODEL_PROTO}
    ${PROTOC_PRG}
  COMMENT "Generate proto descriptor set for ${CP_MODEL_PROTO}"
  VERBATIM)

set(CP_MODEL_PROTO_ROOTS
  operations_research.sat.AllDifferentConstraintProto
  operations_research.sat.AutomatonConstraintProto
  operations_research.sat.BoolArgumentProto
  operations_research.sat.CircuitConstraintProto
  operations_research.sat.ConstraintProto
  operations_research.sat.CpModelProto
  operations_research.sat.CpObjectiveProto
  operations_research.sat.CpSolverResponse
  operations_research.sat.CpSolverSolution
  operations_research.sat.CumulativeConstraintProto
  operations_research.sat.DecisionStrategyProto
  operations_research.sat.DenseMatrixProto
  operations_research.sat.ElementConstraintProto
  operations_research.sat.FloatObjectiveProto
  operations_research.sat.IntegerVariableProto
  operations_research.sat.IntervalConstraintProto
  operations_research.sat.InverseConstraintProto
  operations_research.sat.LinearArgumentProto
  operations_research.sat.LinearConstraintProto
  operations_research.sat.LinearExpressionProto
  operations_research.sat.ListOfVariablesProto
  operations_research.sat.NoOverlap2DConstraintProto
  operations_research.sat.NoOverlapConstraintProto
  operations_research.sat.PartialVariableAssignment
  operations_research.sat.ReservoirConstraintProto
  operations_research.sat.RoutesConstraintProto
  operations_research.sat.SparsePermutationProto
  operations_research.sat.SymmetryProto
  operations_research.sat.TableConstraintProto)
string(JOIN "," CP_MODEL_PROTO_ROOTS_ARG ${CP_MODEL_PROTO_ROOTS})

set(CP_MODEL_PROTO_ENUMS
  operations_research.sat.CpSolverStatus
  operations_research.sat.DecisionStrategyProto.VariableSelectionStrategy
  operations_research.sat.DecisionStrategyProto.DomainReductionStrategy)
string(JOIN "," CP_MODEL_PROTO_ENUMS_ARG ${CP_MODEL_PROTO_ENUMS})

add_custom_command(
  OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/java_cp_model_proto_timestamp
  COMMAND gen_proto_java_swig
    --module_name=cp_model_proto
    --public_javabody
    --roots=${CP_MODEL_PROTO_ROOTS_ARG}
    --enums=${CP_MODEL_PROTO_ENUMS_ARG}
    --descriptor_set=${CP_MODEL_DESCRIPTOR_SET}
    --output_file=${CMAKE_CURRENT_BINARY_DIR}/cp_model_proto.swig
  COMMAND ${CMAKE_COMMAND} -E touch ${CMAKE_CURRENT_BINARY_DIR}/java_cp_model_proto_timestamp
  DEPENDS
    gen_proto_java_swig
    ${CP_MODEL_DESCRIPTOR_SET}
  BYPRODUCTS
    ${CMAKE_CURRENT_BINARY_DIR}/cp_model_proto.swig
  COMMENT "Generate java/cp_model_proto.swig (java_cp_model_proto_timestamp)"
  VERBATIM)

add_custom_target(java_cp_model_proto
  DEPENDS
    ${CMAKE_CURRENT_BINARY_DIR}/java_cp_model_proto_timestamp
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})

# cp_model_proto
set_property(SOURCE "${CMAKE_CURRENT_BINARY_DIR}/cp_model_proto.swig" PROPERTY CPLUSPLUS ON)
set_property(SOURCE "${CMAKE_CURRENT_BINARY_DIR}/cp_model_proto.swig" PROPERTY SWIG_MODULE_NAME cp_model_proto)
set_property(SOURCE "${CMAKE_CURRENT_BINARY_DIR}/cp_model_proto.swig" PROPERTY COMPILE_DEFINITIONS
  ${OR_TOOLS_COMPILE_DEFINITIONS})
set_property(SOURCE "${CMAKE_CURRENT_BINARY_DIR}/cp_model_proto.swig" PROPERTY COMPILE_OPTIONS
  -package ${JAVA_PACKAGE}.sat)

set(SWIG_MODULE_jni_cp_model_proto_EXTRA_DEPS java_cp_model_proto)
swig_add_library(jni_cp_model_proto
  TYPE OBJECT
  LANGUAGE java
  OUTPUT_DIR ${JAVA_PROJECT_DIR}/${JAVA_SRC_PATH}/sat
  SOURCES "${CMAKE_CURRENT_BINARY_DIR}/cp_model_proto.swig")

target_include_directories(jni_cp_model_proto PRIVATE
  ${JNI_INCLUDE_DIRS}
  ${PROJECT_SOURCE_DIR}
  ${PROJECT_BINARY_DIR})
set_target_properties(jni_cp_model_proto PROPERTIES
  SWIG_USE_TARGET_INCLUDE_DIRECTORIES ON
  POSITION_INDEPENDENT_CODE ON)
target_link_libraries(jni_cp_model_proto PRIVATE ortools::ortools)

# sat
set_property(SOURCE sat.swig PROPERTY CPLUSPLUS ON)
set_property(SOURCE sat.swig PROPERTY SWIG_MODULE_NAME main)
set_property(SOURCE sat.swig PROPERTY COMPILE_DEFINITIONS
  ${OR_TOOLS_COMPILE_DEFINITIONS})
set_property(SOURCE sat.swig PROPERTY COMPILE_OPTIONS
  -package ${JAVA_PACKAGE}.sat)

set(SWIG_MODULE_jnisat_EXTRA_DEPS java_cp_model_proto)
swig_add_library(jnisat
  TYPE OBJECT
  LANGUAGE java
  OUTPUT_DIR ${JAVA_PROJECT_DIR}/${JAVA_SRC_PATH}/sat
  SOURCES sat.swig)

target_include_directories(jnisat PRIVATE
  ${JNI_INCLUDE_DIRS}
  ${PROJECT_SOURCE_DIR}
  ${PROJECT_BINARY_DIR})
set_target_properties(jnisat PROPERTIES
  SWIG_USE_TARGET_INCLUDE_DIRECTORIES ON
  POSITION_INDEPENDENT_CODE ON)
target_link_libraries(jnisat PRIVATE ortools::ortools)

if(BUILD_JAVA_TESTING)
  file(GLOB JAVA_SRCS "*Test.java")
  foreach(FILE_NAME IN LISTS JAVA_SRCS)
    add_java_test(FILE_NAME ${FILE_NAME})
  endforeach()
endif()
