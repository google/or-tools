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

if(NOT BUILD_JAVA)
  return()
endif()

# see: https://maven.apache.org/guides/mini/guide-naming-conventions.html
if(RELEASE)
  set(JAVA_RELEASE "")
else()
  set(JAVA_RELEASE "-rc${RC_VERSION}")
endif()

if(NOT TARGET ${PROJECT_NAMESPACE}::ortools)
  message(FATAL_ERROR "Java: missing ${PROJECT_NAMESPACE}::ortools TARGET")
endif()

# Will need swig
set(SWIG_SOURCE_FILE_EXTENSIONS ".i" ".swig")
set(CMAKE_SWIG_FLAGS)
find_package(SWIG REQUIRED)
include(UseSWIG)

if(${SWIG_VERSION} VERSION_GREATER_EQUAL 4)
  list(APPEND CMAKE_SWIG_FLAGS "-doxygen")
endif()

if(UNIX AND NOT APPLE)
  list(APPEND CMAKE_SWIG_FLAGS "-DSWIGWORDSIZE64")
endif()
list(APPEND CMAKE_SWIG_FLAGS "-DOR_DLL=" "-DOR_ROUTING_DLL=" "-DOR_MATH_OPT_DLL=")

# Find Java and JNI
find_package(Java 21 COMPONENTS Development REQUIRED)
find_package(JNI REQUIRED)

# Find maven
# On windows mvn spawn a process while mvn.cmd is a blocking command
if(UNIX)
  find_program(MAVEN_EXECUTABLE mvn)
else()
  find_program(MAVEN_EXECUTABLE mvn.cmd)
endif()
if(NOT MAVEN_EXECUTABLE)
  message(FATAL_ERROR "Check for maven Program: not found")
else()
  message(STATUS "Found Maven: ${MAVEN_EXECUTABLE}")
endif()

# Needed by java/CMakeLists.txt
set(JAVA_DOMAIN_NAME "google")
set(JAVA_DOMAIN_EXTENSION "com")

set(JAVA_GROUP "${JAVA_DOMAIN_EXTENSION}.${JAVA_DOMAIN_NAME}")
set(JAVA_ARTIFACT "ortools")

set(JAVA_PACKAGE "${JAVA_GROUP}.${JAVA_ARTIFACT}")
if(APPLE)
  set(JAVA_PLATFORM_OS "darwin")
elseif(UNIX)
  set(JAVA_PLATFORM_OS "linux")
elseif(WIN32)
  set(JAVA_PLATFORM_OS "win32")
else()
  message(FATAL_ERROR "Unsupported system !")
endif()
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)")
  set(JAVA_PLATFORM_ARCH "aarch64")
else()
  set(JAVA_PLATFORM_ARCH "x86-64")
endif()
set(NATIVE_IDENTIFIER "${JAVA_PLATFORM_OS}-${JAVA_PLATFORM_ARCH}")
# Java Automatic-Module-Name components must be valid Java identifiers (no '-'
# or leading digits) and unique across all native jars listed in pom-full.xml.in.
string(REPLACE "-" "_" JAVA_MODULE_ARCH "${JAVA_PLATFORM_ARCH}")
set(JAVA_NATIVE_MODULE_NAME "${JAVA_PACKAGE}.${JAVA_PLATFORM_OS}.${JAVA_MODULE_ARCH}")
set(JAVA_NATIVE_PROJECT ${JAVA_ARTIFACT}-${NATIVE_IDENTIFIER})
message(STATUS "Java runtime project: ${JAVA_NATIVE_PROJECT}")
set(JAVA_NATIVE_PROJECT_DIR ${PROJECT_BINARY_DIR}/java/${JAVA_NATIVE_PROJECT})
message(STATUS "Java runtime project build path: ${JAVA_NATIVE_PROJECT_DIR}")

set(JAVA_PROJECT ${JAVA_ARTIFACT}-java)
message(STATUS "Java project: ${JAVA_PROJECT}")
set(JAVA_PROJECT_DIR ${PROJECT_BINARY_DIR}/java/${JAVA_PROJECT})
message(STATUS "Java project build path: ${JAVA_PROJECT_DIR}")

if(WIN32)
  set(JAVA_MVN_GPG_VERSION "1.6")
else()
  set(JAVA_MVN_GPG_VERSION "3.2.5")
endif()

##################
##  PROTO FILE  ##
##################
# Generate Protobuf java sources
include(generated/protos)
set(PROTO_JAVAS)
foreach(PROTO_FILE IN LISTS ORTOOLS_JAVA_PROTOS)
  #message(STATUS "protoc proto(java): ${PROTO_FILE}")
  get_filename_component(PROTO_DIR ${PROTO_FILE} DIRECTORY)
  string(REGEX REPLACE "_" "" PROTO_DIR ${PROTO_DIR})
  get_filename_component(PROTO_NAME ${PROTO_FILE} NAME_WE)
  set(PROTO_OUT java/${JAVA_PROJECT}/src/main/java/com/google/${PROTO_DIR})
  set(PROTO_JAVA ${PROTO_OUT}/${PROTO_NAME}_timestamp)
  #message(STATUS "protoc java: ${PROTO_JAVA}")
  add_custom_command(
    OUTPUT ${PROTO_JAVA}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${PROTO_OUT}
    COMMAND ${PROTOC_PRG}
    "--proto_path=${PROJECT_SOURCE_DIR}"
    ${PROTO_DIRS}
    "--java_out=${PROJECT_BINARY_DIR}/java/${JAVA_PROJECT}/src/main/java"
    ${PROTO_FILE}
    COMMAND ${CMAKE_COMMAND} -E touch ${PROTO_JAVA}
    DEPENDS
      ${PROJECT_SOURCE_DIR}/${PROTO_FILE}
      ${PROTOC_PRG}
    COMMENT "Generate Java protocol buffer for ${PROJECT_SOURCE_DIR}/${PROTO_FILE}"
    VERBATIM
    WORKING_DIRECTORY ${PROJECT_BINARY_DIR})
  list(APPEND PROTO_JAVAS ${PROTO_JAVA})
endforeach()
add_custom_target(Java${PROJECT_NAME}_proto
  DEPENDS
    ${PROTO_JAVAS})

# Create the native library
add_library(jni${JAVA_ARTIFACT} SHARED "")
set_target_properties(jni${JAVA_ARTIFACT} PROPERTIES
  POSITION_INDEPENDENT_CODE ON)
# note: macOS is APPLE and also UNIX !
if(APPLE)
  set_target_properties(jni${JAVA_ARTIFACT} PROPERTIES INSTALL_RPATH "@loader_path")
  # Xcode fails to build if library doesn't contains at least one source file.
  if(XCODE)
    file(GENERATE
      OUTPUT ${PROJECT_BINARY_DIR}/jni${JAVA_ARTIFACT}/version.cpp
      CONTENT "namespace {char* version = \"${PROJECT_VERSION}\";}")
    target_sources(jni${JAVA_ARTIFACT} PRIVATE ${PROJECT_BINARY_DIR}/jni${JAVA_ARTIFACT}/version.cpp)
  endif()
elseif(UNIX)
  set_target_properties(jni${JAVA_ARTIFACT} PROPERTIES INSTALL_RPATH "$ORIGIN")
endif()

set(JAVA_SRC_PATH src/main/java/${JAVA_DOMAIN_EXTENSION}/${JAVA_DOMAIN_NAME}/${JAVA_ARTIFACT})
set(JAVA_TEST_PATH src/test/java/${JAVA_DOMAIN_EXTENSION}/${JAVA_DOMAIN_NAME}/${JAVA_ARTIFACT})
set(JAVA_RESSOURCES_PATH src/main/resources)

#################
##  Java Test  ##
#################
# add_java_test()
# CMake function to generate and build java test.
# Parameters:
#  FILE_NAME: the Java filename
#  COMPONENT_NAME: name of the ortools/ subdir where the test is located
#  note: automatically determined if located in ortools/<component>/java/
#  [DISABLED]: register the CTest entry as DISABLED
#  [TEST_SWIG_TARGETS <targets...>]: `ortools_java_swig(... TESTONLY)` targets
#    whose generated `.java` sources and shared JNI libraries this test uses
# e.g.:
# add_java_test(
#   FILE_NAME
#     ${PROJECT_SOURCE_DIR}/ortools/foo/java/BarTest.java
#   COMPONENT_NAME
#     foo
# )
function(add_java_test)
  set(options "DISABLED")
  set(oneValueArgs FILE_NAME COMPONENT_NAME)
  set(multiValueArgs TEST_SWIG_TARGETS)
  cmake_parse_arguments(TEST
    "${options}"
    "${oneValueArgs}"
    "${multiValueArgs}"
    ${ARGN}
  )
  if(NOT TEST_FILE_NAME)
    message(FATAL_ERROR "no FILE_NAME provided")
  endif()
  if(NOT BUILD_JAVA_TESTING)
    return()
  endif()
  get_filename_component(TEST_NAME ${TEST_FILE_NAME} NAME_WE)

  message(STATUS "Configuring test ${TEST_FILE_NAME} ...")

  if(NOT TEST_COMPONENT_NAME)
    # test is located in ortools/<component_name>/java/
    get_filename_component(WRAPPER_DIR ${TEST_FILE_NAME} DIRECTORY)
    get_filename_component(COMPONENT_DIR ${WRAPPER_DIR} DIRECTORY)
    get_filename_component(COMPONENT_NAME ${COMPONENT_DIR} NAME)
  else()
    set(COMPONENT_NAME ${TEST_COMPONENT_NAME})
  endif()

  set(JAVA_TEST_DIR ${PROJECT_BINARY_DIR}/java/${COMPONENT_NAME}/${TEST_NAME})
  message(STATUS "build path: ${JAVA_TEST_DIR}")

  add_custom_command(
    OUTPUT ${JAVA_TEST_DIR}/${JAVA_TEST_PATH}/${TEST_NAME}.java
    COMMAND ${CMAKE_COMMAND} -E make_directory
      ${JAVA_TEST_DIR}/${JAVA_TEST_PATH}
    COMMAND ${CMAKE_COMMAND} -E copy
      ${TEST_FILE_NAME}
      ${JAVA_TEST_DIR}/${JAVA_TEST_PATH}/
    MAIN_DEPENDENCY ${TEST_FILE_NAME}
    VERBATIM
  )

  set(_extra_compile_cmds)
  set(_extra_compile_deps)
  set(_lib_dirs)
  foreach(_swig_target IN LISTS TEST_TEST_SWIG_TARGETS)
    get_target_property(_swig_src_dir "${_swig_target}" ORTOOLS_JAVA_SWIG_TEST_SRC_DIR)
    if(NOT _swig_src_dir)
      message(FATAL_ERROR
        "add_java_test: TEST_SWIG_TARGETS entry '${_swig_target}' was not created by ortools_java_swig(... TESTONLY)")
    endif()
    list(APPEND _extra_compile_cmds
      COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${_swig_src_dir}"
        "${JAVA_TEST_DIR}/src/test/java")
    list(APPEND _extra_compile_deps "${_swig_target}")
    list(APPEND _lib_dirs "$<TARGET_FILE_DIR:${_swig_target}>")
  endforeach()

  string(TOLOWER ${TEST_NAME} JAVA_TEST_PROJECT)
  if(_lib_dirs)
    if(WIN32)
      set(_path_sep "$<SEMICOLON>")
    else()
      set(_path_sep ":")
    endif()
    list(JOIN _lib_dirs "${_path_sep}" _joined_lib_dirs)
    set(JAVA_TEST_ARGLINE " \"-Djava.library.path=${_joined_lib_dirs}\"")
    configure_file(
      ${PROJECT_SOURCE_DIR}/ortools/java/pom-test.xml.in
      ${JAVA_TEST_DIR}/generated/pom.xml.in
      @ONLY)
    file(GENERATE
      OUTPUT ${JAVA_TEST_DIR}/generated/$<CONFIG>/pom.xml
      INPUT ${JAVA_TEST_DIR}/generated/pom.xml.in)
    add_custom_command(
      OUTPUT ${JAVA_TEST_DIR}/pom.xml
      COMMAND ${CMAKE_COMMAND} -E copy
        "${JAVA_TEST_DIR}/generated/$<CONFIG>/pom.xml"
        "${JAVA_TEST_DIR}/pom.xml"
      DEPENDS
        ${JAVA_TEST_DIR}/generated/$<CONFIG>/pom.xml
      VERBATIM)
  else()
    set(JAVA_TEST_ARGLINE "")
    configure_file(
      ${PROJECT_SOURCE_DIR}/ortools/java/pom-test.xml.in
      ${JAVA_TEST_DIR}/pom.xml
      @ONLY)
  endif()

  add_custom_command(
    OUTPUT ${JAVA_TEST_DIR}/timestamp
    ${_extra_compile_cmds}
    COMMAND ${MAVEN_EXECUTABLE} test-compile -B
    COMMAND ${CMAKE_COMMAND} -E touch ${JAVA_TEST_DIR}/timestamp
    DEPENDS
      ${JAVA_TEST_DIR}/pom.xml
      ${JAVA_TEST_DIR}/${JAVA_TEST_PATH}/${TEST_NAME}.java
      ${_extra_compile_deps}
      java_maven_warmup
    BYPRODUCTS
      ${JAVA_TEST_DIR}/target
    COMMENT "Compiling Java ${COMPONENT_NAME}/${TEST_NAME}.java (${JAVA_TEST_DIR}/timestamp)"
    WORKING_DIRECTORY ${JAVA_TEST_DIR}
    VERBATIM)

  add_custom_target(java_${COMPONENT_NAME}_${TEST_NAME} ALL
    DEPENDS
      ${JAVA_TEST_DIR}/timestamp
    WORKING_DIRECTORY ${JAVA_TEST_DIR})

  add_test(
    NAME java_${COMPONENT_NAME}_${TEST_NAME}
    COMMAND ${MAVEN_EXECUTABLE} test
    WORKING_DIRECTORY ${JAVA_TEST_DIR})
  if(WIN32 AND _lib_dirs)
    set(_env_mods)
    foreach(_dir IN LISTS _lib_dirs)
      list(APPEND _env_mods "PATH=path_list_prepend:${_dir}")
    endforeach()
    set_tests_properties(java_${COMPONENT_NAME}_${TEST_NAME}
      PROPERTIES ENVIRONMENT_MODIFICATION "${_env_mods}")
  endif()
  if(TEST_DISABLED)
    set_tests_properties(java_${COMPONENT_NAME}_${TEST_NAME}
      PROPERTIES DISABLED TRUE)
  endif()
  message(STATUS "Configuring test ${TEST_FILE_NAME} ...DONE")
endfunction()

###################
##  Java Sample  ##
###################
# add_java_sample()
# CMake function to generate and build java sample.
# Parameters:
#  FILE_NAME: the Java filename
#  COMPONENT_NAME: name of the ortools/ subdir where the sample is located
#  [DISABLED]: register the CTest entry as DISABLED
# e.g.:
# add_java_sample(
#   FILE_NAME
#     ${PROJECT_SOURCE_DIR}/ortools/foo/samples/java/Bar.java
#   COMPONENT_NAME
#     foo
# )
function(add_java_sample)
  set(options "DISABLED")
  set(oneValueArgs FILE_NAME COMPONENT_NAME)
  set(multiValueArgs "")
  cmake_parse_arguments(SAMPLE
    "${options}"
    "${oneValueArgs}"
    "${multiValueArgs}"
    ${ARGN}
  )
  if(NOT SAMPLE_FILE_NAME)
    message(FATAL_ERROR "no FILE_NAME provided")
  endif()
  get_filename_component(SAMPLE_NAME ${SAMPLE_FILE_NAME} NAME_WE)

  message(STATUS "Configuring sample ${SAMPLE_FILE_NAME} ...")

  if(NOT SAMPLE_COMPONENT_NAME)
    message(FATAL_ERROR "no COMPONENT_NAME provided")
  endif()
  set(COMPONENT_NAME ${SAMPLE_COMPONENT_NAME})
  string(REPLACE "_" "" COMPONENT_NAME_LOWER ${COMPONENT_NAME})

  set(SAMPLE_DIR ${PROJECT_BINARY_DIR}/java/${COMPONENT_NAME}/${SAMPLE_NAME})
  message(STATUS "build path: ${SAMPLE_DIR}")

  add_custom_command(
    OUTPUT ${SAMPLE_DIR}/${JAVA_SRC_PATH}/${COMPONENT_NAME_LOWER}/samples/${SAMPLE_NAME}.java
    COMMAND ${CMAKE_COMMAND} -E make_directory
      ${SAMPLE_DIR}/${JAVA_SRC_PATH}/${COMPONENT_NAME_LOWER}/samples
    COMMAND ${CMAKE_COMMAND} -E copy
      ${SAMPLE_FILE_NAME}
      ${SAMPLE_DIR}/${JAVA_SRC_PATH}/${COMPONENT_NAME_LOWER}/samples/
    MAIN_DEPENDENCY ${SAMPLE_FILE_NAME}
    VERBATIM
  )

  string(TOLOWER ${SAMPLE_NAME} JAVA_SAMPLE_PROJECT)
  set(JAVA_MAIN_CLASS
    "${JAVA_PACKAGE}.${COMPONENT_NAME_LOWER}.samples.${SAMPLE_NAME}")
  configure_file(
    ${PROJECT_SOURCE_DIR}/ortools/java/pom-sample.xml.in
    ${SAMPLE_DIR}/pom.xml
    @ONLY)

  add_custom_command(
    OUTPUT ${SAMPLE_DIR}/timestamp
    COMMAND ${MAVEN_EXECUTABLE} compile -B
    COMMAND ${CMAKE_COMMAND} -E touch ${SAMPLE_DIR}/timestamp
    DEPENDS
      ${SAMPLE_DIR}/pom.xml
      ${SAMPLE_DIR}/${JAVA_SRC_PATH}/${COMPONENT_NAME_LOWER}/samples/${SAMPLE_NAME}.java
      java_maven_warmup
    BYPRODUCTS
      ${SAMPLE_DIR}/target
    COMMENT "Compiling Java sample ${COMPONENT_NAME}/${SAMPLE_NAME}.java (${SAMPLE_DIR}/timestamp)"
    WORKING_DIRECTORY ${SAMPLE_DIR})

  add_custom_target(java_${COMPONENT_NAME}_${SAMPLE_NAME} ALL
    DEPENDS
      ${SAMPLE_DIR}/timestamp
    WORKING_DIRECTORY ${SAMPLE_DIR})

  if(BUILD_JAVA_TESTING)
    add_test(
      NAME java_${COMPONENT_NAME}_${SAMPLE_NAME}
      COMMAND ${MAVEN_EXECUTABLE} exec:java
      WORKING_DIRECTORY ${SAMPLE_DIR})
    if(SAMPLE_DISABLED)
      set_tests_properties(java_${COMPONENT_NAME}_${SAMPLE_NAME}
        PROPERTIES DISABLED TRUE)
    endif()
  endif()
  message(STATUS "Configuring sample ${SAMPLE_FILE_NAME} ...DONE")
endfunction()

#####################
##  JAVA WRAPPERS  ##
#####################
list(APPEND CMAKE_SWIG_FLAGS "-I${PROJECT_SOURCE_DIR}")

# ortools_java_copy()
# Stages pure-Java (`.java`) source files into
# `${JAVA_PROJECT_DIR}/src/main/java/${DESTINATION}` and registers them as
# dependencies of `java_install`.
function(ortools_java_copy)
  set(options "")
  set(oneValueArgs DESTINATION)
  set(multiValueArgs FILES)
  cmake_parse_arguments(COPY
    "${options}"
    "${oneValueArgs}"
    "${multiValueArgs}"
    ${ARGN}
  )
  if(NOT COPY_DESTINATION)
    message(FATAL_ERROR "ortools_java_copy: no DESTINATION provided")
  endif()
  set(_dst_dir "${JAVA_PROJECT_DIR}/src/main/java/${COPY_DESTINATION}")
  foreach(_src IN LISTS COPY_FILES)
    cmake_path(GET _src FILENAME _name)
    set(_dst "${_dst_dir}/${_name}")
    configure_file("${_src}" "${_dst}" COPYONLY)
    set_property(GLOBAL APPEND PROPERTY ORTOOLS_JAVA_STAGED_FILES "${_dst}")
  endforeach()
endfunction()

# ortools_java_swig()
# Builds a Java SWIG JNI library from a `.swig` / `.i` file.
# Production targets build an `OBJECT` library linked into `jni${JAVA_ARTIFACT}`
# and emit `.java` sources into `${JAVA_PROJECT_DIR}/src/main/java/<package>`.
# `TESTONLY` targets are gated on `BUILD_JAVA_TESTING`, build a standalone
# `SHARED` library (not linked into `jni${JAVA_ARTIFACT}`), and emit `.java`
# sources under `${PROJECT_BINARY_DIR}/java/test_src/${NAME}/<package>`.
function(ortools_java_swig)
  set(options "TESTONLY")
  set(oneValueArgs NAME SOURCE PACKAGE MODULE_NAME)
  set(multiValueArgs EXTRA_DEPS LINK_LIBRARIES)
  cmake_parse_arguments(SWIG
    "${options}"
    "${oneValueArgs}"
    "${multiValueArgs}"
    ${ARGN}
  )
  if(NOT SWIG_NAME OR NOT SWIG_SOURCE OR NOT SWIG_PACKAGE)
    message(FATAL_ERROR "ortools_java_swig: NAME, SOURCE, and PACKAGE are required")
  endif()
  if(SWIG_TESTONLY AND NOT BUILD_JAVA_TESTING)
    return()
  endif()

  string(REPLACE "." "/" _pkg_path "${SWIG_PACKAGE}")
  if(SWIG_TESTONLY)
    set(_lib_type SHARED)
    set(_java_out_dir "${PROJECT_BINARY_DIR}/java/test_src/${SWIG_NAME}/${_pkg_path}")
  else()
    set(_lib_type OBJECT)
    set(_java_out_dir "${JAVA_PROJECT_DIR}/src/main/java/${_pkg_path}")
  endif()

  set_property(SOURCE "${SWIG_SOURCE}" PROPERTY CPLUSPLUS ON)
  if(SWIG_MODULE_NAME)
    set_property(SOURCE "${SWIG_SOURCE}" PROPERTY SWIG_MODULE_NAME "${SWIG_MODULE_NAME}")
  endif()
  set_property(SOURCE "${SWIG_SOURCE}" PROPERTY COMPILE_DEFINITIONS
    ${OR_TOOLS_COMPILE_DEFINITIONS})
  set_property(SOURCE "${SWIG_SOURCE}" PROPERTY COMPILE_OPTIONS
    -package "${SWIG_PACKAGE}")

  if(SWIG_EXTRA_DEPS)
    set(SWIG_MODULE_${SWIG_NAME}_EXTRA_DEPS ${SWIG_EXTRA_DEPS})
  endif()
  swig_add_library(${SWIG_NAME}
    TYPE ${_lib_type}
    LANGUAGE java
    OUTPUT_DIR "${_java_out_dir}"
    SOURCES "${SWIG_SOURCE}")

  target_include_directories(${SWIG_NAME} PRIVATE
    ${JNI_INCLUDE_DIRS}
    ${PROJECT_SOURCE_DIR}
    ${PROJECT_BINARY_DIR})
  set_target_properties(${SWIG_NAME} PROPERTIES
    SWIG_USE_TARGET_INCLUDE_DIRECTORIES ON
    POSITION_INDEPENDENT_CODE ON)
  target_link_libraries(${SWIG_NAME} PRIVATE
    ${PROJECT_NAMESPACE}::ortools
    ${SWIG_LINK_LIBRARIES})

  if(SWIG_TESTONLY)
    if(APPLE)
      set_target_properties(${SWIG_NAME} PROPERTIES INSTALL_RPATH "@loader_path")
    elseif(UNIX)
      set_target_properties(${SWIG_NAME} PROPERTIES INSTALL_RPATH "$ORIGIN")
    endif()
    set_target_properties(${SWIG_NAME} PROPERTIES
      ORTOOLS_JAVA_SWIG_TEST_SRC_DIR "${PROJECT_BINARY_DIR}/java/test_src/${SWIG_NAME}")
  else()
    target_link_libraries(jni${JAVA_ARTIFACT} PRIVATE ${SWIG_NAME})
  endif()
endfunction()

# ortools_java_swig_proto_library()
# Keep in sync with `or_java_swig_proto_library` in `bazel/or_codegen_rules.bzl`.
# Emits a proto descriptor set with protoc, invokes `gen_proto_java_swig` to
# generate `<OUTPUT_BASE>.swig`, and compiles it via `ortools_java_swig()`.
function(ortools_java_swig_proto_library)
  set(options "DIRECTORS;PUBLIC_JAVABODY;INCLUDE_IMPORTS;TESTONLY")
  set(oneValueArgs NAME MODULE_NAME OUTPUT_BASE PROTO TOOL PACKAGE)
  set(multiValueArgs ROOTS ENUMS LINK_LIBRARIES)
  cmake_parse_arguments(GEN
    "${options}"
    "${oneValueArgs}"
    "${multiValueArgs}"
    ${ARGN}
  )
  if(NOT GEN_NAME OR NOT GEN_OUTPUT_BASE OR NOT GEN_PROTO OR NOT GEN_TOOL
     OR NOT GEN_PACKAGE OR NOT GEN_ROOTS)
    message(FATAL_ERROR
      "ortools_java_swig_proto_library: NAME, OUTPUT_BASE, PROTO, TOOL, PACKAGE, and ROOTS are required")
  endif()
  if(GEN_TESTONLY AND NOT BUILD_JAVA_TESTING)
    return()
  endif()

  if(GEN_MODULE_NAME)
    set(_module_name "${GEN_MODULE_NAME}")
  else()
    set(_module_name "${GEN_NAME}")
  endif()

  cmake_path(GET GEN_OUTPUT_BASE PARENT_PATH _out_dir)
  set(_desc "${GEN_OUTPUT_BASE}-descriptor-set.proto.bin")
  set(_swig "${GEN_OUTPUT_BASE}.swig")
  set(_protoc_extra "")
  if(GEN_INCLUDE_IMPORTS)
    list(APPEND _protoc_extra "--include_imports")
  endif()
  add_custom_command(
    OUTPUT "${_desc}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${_out_dir}"
    COMMAND ${PROTOC_PRG}
      "--proto_path=${PROJECT_SOURCE_DIR}"
      ${PROTO_DIRS}
      "--descriptor_set_out=${_desc}"
      ${_protoc_extra}
      "${GEN_PROTO}"
    DEPENDS "${PROJECT_SOURCE_DIR}/${GEN_PROTO}" ${PROTOC_PRG}
    COMMENT "Generate proto descriptor set for ${GEN_PROTO}"
    VERBATIM)

  list(JOIN GEN_ROOTS "," _roots)
  set(_gen_args "--module_name=${_module_name}")
  if(GEN_DIRECTORS)
    list(APPEND _gen_args "--directors")
  endif()
  if(GEN_PUBLIC_JAVABODY)
    list(APPEND _gen_args "--public_javabody")
  endif()
  list(APPEND _gen_args "--roots=${_roots}")
  if(GEN_ENUMS)
    list(JOIN GEN_ENUMS "," _enums)
    list(APPEND _gen_args "--enums=${_enums}")
  endif()
  list(APPEND _gen_args
    "--descriptor_set=${_desc}"
    "--output_file=${_swig}")

  add_custom_command(
    OUTPUT "${_swig}"
    COMMAND $<TARGET_FILE:${GEN_TOOL}> ${_gen_args}
    DEPENDS ${GEN_TOOL} "${_desc}"
    COMMENT "Generate Java SWIG ${GEN_OUTPUT_BASE}.swig"
    VERBATIM)
  add_custom_target(${GEN_NAME}_gen DEPENDS "${_swig}")

  set(_swig_opts)
  if(GEN_TESTONLY)
    list(APPEND _swig_opts TESTONLY)
  endif()
  ortools_java_swig(
    NAME ${GEN_NAME}
    SOURCE "${_swig}"
    PACKAGE "${GEN_PACKAGE}"
    MODULE_NAME "${_module_name}"
    EXTRA_DEPS ${GEN_NAME}_gen
    LINK_LIBRARIES ${GEN_LINK_LIBRARIES}
    ${_swig_opts})
endfunction()

# Swig wrap all libraries
foreach(SUBPROJECT IN ITEMS
 algorithms
 graph
 init
 linear_solver
 constraint_solver
 routing)
  add_subdirectory(ortools/${SUBPROJECT}/java)
  target_link_libraries(jni${JAVA_ARTIFACT} PRIVATE jni${SUBPROJECT})
endforeach()
# from ortools/linear_solver/java
target_link_libraries(jni${JAVA_ARTIFACT} PRIVATE jnimodelbuilder)
add_subdirectory(ortools/math_opt/core/java)
target_link_libraries(jni${JAVA_ARTIFACT} PRIVATE mathopt_java_jni_helper)
target_link_libraries(jni${JAVA_ARTIFACT} PRIVATE jnimathopt)
add_subdirectory(ortools/util/java)
target_link_libraries(jni${JAVA_ARTIFACT} PRIVATE util_java_jni_helper)
target_link_libraries(jni${JAVA_ARTIFACT} PRIVATE jni_sorted_interval_list)
target_link_libraries(jni${JAVA_ARTIFACT} PRIVATE jni_java_swig_solve_interrupter)
add_subdirectory(ortools/sat/java)
target_link_libraries(jni${JAVA_ARTIFACT} PRIVATE jnisat)
target_link_libraries(jni${JAVA_ARTIFACT} PRIVATE jni_cp_model_proto)

#################################
##  Java Native Maven Package  ##
#################################
file(MAKE_DIRECTORY ${JAVA_NATIVE_PROJECT_DIR}/${JAVA_RESSOURCES_PATH}/${JAVA_NATIVE_PROJECT})

configure_file(
  ${PROJECT_SOURCE_DIR}/ortools/java/pom-native.xml.in
  ${JAVA_NATIVE_PROJECT_DIR}/pom.xml
  @ONLY)

set(is_windows "$<PLATFORM_ID:Windows>")
set(is_not_windows "$<NOT:$<PLATFORM_ID:Windows>>")

set(need_unix_zlib_lib "$<AND:${is_not_windows},$<BOOL:${BUILD_ZLIB}>>")
set(need_windows_zlib_lib "$<AND:${is_windows},$<BOOL:${BUILD_ZLIB}>>")

set(need_unix_bzip2_lib "$<AND:${is_not_windows},$<BOOL:${BUILD_BZip2}>>")
set(need_windows_bzip2_lib "$<AND:${is_windows},$<BOOL:${BUILD_BZip2}>>")

set(need_unix_re2_lib "$<AND:${is_not_windows},$<BOOL:${BUILD_re2}>>")
set(need_windows_re2_lib "$<AND:${is_windows},$<BOOL:${BUILD_re2}>>")

set(need_unix_protobuf_lib "$<AND:${is_not_windows},$<BOOL:${BUILD_Protobuf}>>")
set(need_windows_protobuf_lib "$<AND:${is_windows},$<BOOL:${BUILD_Protobuf}>>")

set(need_unix_coinutils_lib "$<AND:${is_not_windows},$<BOOL:${BUILD_CoinUtils}>>")
set(need_unix_osi_lib "$<AND:${is_not_windows},$<BOOL:${BUILD_Osi}>>")
set(need_unix_clp_lib "$<AND:${is_not_windows},$<BOOL:${BUILD_Clp}>>")
set(need_unix_cgl_lib "$<AND:${is_not_windows},$<BOOL:${BUILD_Cgl}>>")
set(need_unix_cbc_lib "$<AND:${is_not_windows},$<BOOL:${BUILD_Cbc}>>")

set(need_unix_highs_lib "$<AND:${is_not_windows},$<BOOL:${BUILD_HIGHS}>>")
set(need_windows_highs_lib "$<AND:${is_windows},$<BOOL:${BUILD_HIGHS}>>")

set(need_unix_scip_lib "$<AND:${is_not_windows},$<BOOL:${BUILD_SCIP}>>")
set(need_windows_scip_lib "$<AND:${is_windows},$<BOOL:${BUILD_SCIP}>>")

set(is_ortools_shared "$<STREQUAL:$<TARGET_PROPERTY:ortools_core,TYPE>,SHARED_LIBRARY>")
set(need_unix_ortools_lib "$<AND:${is_not_windows},${is_ortools_shared}>")
set(need_windows_ortools_lib "$<AND:${is_windows},${is_ortools_shared}>")

set(_absl_shared_libs)
set(_absl_copy_cmd)
if(BUILD_absl)
  if(WIN32)
    if(TARGET absl::abseil_dll)
      set(_absl_shared_libs absl::abseil_dll)
      set(_absl_copy_cmd
        COMMAND ${CMAKE_COMMAND} -E copy
          $<TARGET_FILE:absl::abseil_dll>
          ${JAVA_RESSOURCES_PATH}/${JAVA_NATIVE_PROJECT}/)
    endif()
  else()
    # Walk transitive link deps of `ortools` and `jniortools` so every
    # `libabsl_*.so`/`.dylib` loaded at runtime is bundled into the native jar.
    _ortools_collect_absl_shared_libs(_absl_shared_libs
      ${PROJECT_NAMESPACE}::ortools
      jni${JAVA_ARTIFACT})
    if(_absl_shared_libs)
      set(_absl_soname_files)
      foreach(_t IN LISTS _absl_shared_libs)
        list(APPEND _absl_soname_files "$<TARGET_SONAME_FILE:${_t}>")
      endforeach()
      set(_absl_copy_cmd
        COMMAND ${CMAKE_COMMAND} -E copy
          ${_absl_soname_files}
          ${JAVA_RESSOURCES_PATH}/${JAVA_NATIVE_PROJECT}/)
    endif()
  endif()
endif()

set(_ortools_shared_libs)
set(_ortools_shared_libs_files)
foreach(_lib IN ITEMS
    ortools_proto
    ortools_core
    ortools_packing
    ortools_scheduling
    ortools_routing
    ortools_math_opt)
  if(TARGET ${PROJECT_NAMESPACE}::${_lib})
    list(APPEND _ortools_shared_libs ${PROJECT_NAMESPACE}::${_lib})
    list(APPEND _ortools_shared_libs_files
      $<${need_unix_ortools_lib}:$<TARGET_SONAME_FILE:${PROJECT_NAMESPACE}::${_lib}>>
      $<${need_windows_ortools_lib}:$<TARGET_FILE:${PROJECT_NAMESPACE}::${_lib}>>)
  endif()
endforeach()
set(_ortools_copy_cmd)
if(_ortools_shared_libs_files)
  set(_ortools_copy_cmd
    COMMAND ${CMAKE_COMMAND} -E
      $<IF:${is_ortools_shared},copy,true>
      ${_ortools_shared_libs_files}
      ${JAVA_RESSOURCES_PATH}/${JAVA_NATIVE_PROJECT}/)
endif()

add_custom_command(
  OUTPUT ${JAVA_NATIVE_PROJECT_DIR}/timestamp
  COMMAND ${CMAKE_COMMAND} -E remove -f timestamp
  COMMAND ${CMAKE_COMMAND} -E make_directory ${JAVA_RESSOURCES_PATH}/${JAVA_NATIVE_PROJECT}
  COMMAND ${CMAKE_COMMAND} -E
    $<IF:$<BOOL:${BUILD_ZLIB}>,copy,true>
    $<${need_unix_zlib_lib}:$<TARGET_SONAME_FILE:ZLIB::ZLIB>>
    $<${need_windows_zlib_lib}:$<TARGET_FILE:ZLIB::ZLIB>>
    ${JAVA_RESSOURCES_PATH}/${JAVA_NATIVE_PROJECT}/
  COMMAND ${CMAKE_COMMAND} -E
    $<IF:$<BOOL:${BUILD_BZip2}>,copy,true>
    $<${need_unix_bzip2_lib}:$<TARGET_SONAME_FILE:BZip2::BZip2>>
    $<${need_windows_bzip2_lib}:$<TARGET_FILE:BZip2::BZip2>>
    ${JAVA_RESSOURCES_PATH}/${JAVA_NATIVE_PROJECT}/
  ${_absl_copy_cmd}

  COMMAND ${CMAKE_COMMAND} -E
    $<IF:$<BOOL:${BUILD_re2}>,copy,true>
    $<${need_unix_re2_lib}:$<TARGET_SONAME_FILE:re2::re2>>
    $<${need_windows_re2_lib}:$<TARGET_FILE:re2::re2>>
    ${JAVA_RESSOURCES_PATH}/${JAVA_NATIVE_PROJECT}/

  COMMAND ${CMAKE_COMMAND} -E
    $<IF:$<BOOL:${BUILD_Protobuf}>,copy,true>
    $<${need_unix_protobuf_lib}:$<TARGET_SONAME_FILE:protobuf::libprotobuf>>
    $<${need_unix_protobuf_lib}:$<TARGET_SONAME_FILE:utf8_validity>>
    $<${need_windows_protobuf_lib}:$<TARGET_FILE:protobuf::libprotobuf>>
    $<${need_windows_protobuf_lib}:$<TARGET_FILE:utf8_validity>>
    ${JAVA_RESSOURCES_PATH}/${JAVA_NATIVE_PROJECT}/

  COMMAND ${CMAKE_COMMAND} -E
    $<IF:${need_unix_coinutils_lib},copy,true>
    $<${need_unix_coinutils_lib}:$<TARGET_SONAME_FILE:Coin::CoinUtils>>
    ${JAVA_RESSOURCES_PATH}/${JAVA_NATIVE_PROJECT}/
  COMMAND ${CMAKE_COMMAND} -E
    $<IF:${need_unix_osi_lib},copy,true>
    $<${need_unix_osi_lib}:$<TARGET_SONAME_FILE:Coin::Osi>>
    ${JAVA_RESSOURCES_PATH}/${JAVA_NATIVE_PROJECT}/
  COMMAND ${CMAKE_COMMAND} -E
    $<IF:${need_unix_clp_lib},copy,true>
    $<${need_unix_clp_lib}:$<TARGET_SONAME_FILE:Coin::Clp>>
    $<${need_unix_clp_lib}:$<TARGET_SONAME_FILE:Coin::OsiClp>>
    $<${need_unix_clp_lib}:$<TARGET_SONAME_FILE:Coin::ClpSolver>>
    ${JAVA_RESSOURCES_PATH}/${JAVA_NATIVE_PROJECT}/
  COMMAND ${CMAKE_COMMAND} -E
    $<IF:${need_unix_cgl_lib},copy,true>
    $<${need_unix_cgl_lib}:$<TARGET_SONAME_FILE:Coin::Cgl>>
    ${JAVA_RESSOURCES_PATH}/${JAVA_NATIVE_PROJECT}/
  COMMAND ${CMAKE_COMMAND} -E
    $<IF:${need_unix_cbc_lib},copy,true>
    $<${need_unix_cbc_lib}:$<TARGET_SONAME_FILE:Coin::Cbc>>
    $<${need_unix_cbc_lib}:$<TARGET_SONAME_FILE:Coin::OsiCbc>>
    $<${need_unix_cbc_lib}:$<TARGET_SONAME_FILE:Coin::CbcSolver>>
    ${JAVA_RESSOURCES_PATH}/${JAVA_NATIVE_PROJECT}/

  COMMAND ${CMAKE_COMMAND} -E
    $<IF:$<BOOL:${BUILD_HIGHS}>,copy,true>
    $<${need_unix_highs_lib}:$<TARGET_SONAME_FILE:highs::highs>>
    $<${need_windows_highs_lib}:$<TARGET_FILE:highs::highs>>
    ${JAVA_RESSOURCES_PATH}/${JAVA_NATIVE_PROJECT}/

  COMMAND ${CMAKE_COMMAND} -E
    $<IF:$<BOOL:${BUILD_SCIP}>,copy,true>
    $<${need_unix_scip_lib}:$<TARGET_SONAME_FILE:SCIP::libscip>>
    $<${need_windows_scip_lib}:$<TARGET_FILE:SCIP::libscip>>
    ${JAVA_RESSOURCES_PATH}/${JAVA_NATIVE_PROJECT}/

  ${_ortools_copy_cmd}

  COMMAND ${CMAKE_COMMAND} -E copy
    $<TARGET_FILE:jni${JAVA_ARTIFACT}>
    ${JAVA_RESSOURCES_PATH}/${JAVA_NATIVE_PROJECT}/

  COMMAND ${MAVEN_EXECUTABLE} install -B $<$<BOOL:${SKIP_GPG}>:-Dgpg.skip=true>
  COMMAND ${CMAKE_COMMAND} -E touch ${JAVA_NATIVE_PROJECT_DIR}/timestamp
  DEPENDS
    ${JAVA_NATIVE_PROJECT_DIR}/pom.xml
    Java${PROJECT_NAME}_proto
    jni${JAVA_ARTIFACT}
    ${_absl_shared_libs}
    ${_ortools_shared_libs}
  BYPRODUCTS
    ${JAVA_NATIVE_PROJECT_DIR}/target
  COMMENT "Generate Java native package ${JAVA_NATIVE_PROJECT} (${JAVA_NATIVE_PROJECT_DIR}/timestamp)"
  WORKING_DIRECTORY ${JAVA_NATIVE_PROJECT_DIR}
  COMMAND_EXPAND_LISTS)

add_custom_target(java_native_install
  DEPENDS
    ${JAVA_NATIVE_PROJECT_DIR}/timestamp
  WORKING_DIRECTORY ${JAVA_NATIVE_PROJECT_DIR})

add_custom_target(java_native_package
  COMMAND ${MAVEN_EXECUTABLE} package -B $<$<BOOL:${BUILD_FAT_JAR}>:-Dfatjar=true>
  WORKING_DIRECTORY ${JAVA_NATIVE_PROJECT_DIR})
add_dependencies(java_native_package java_native_install)

add_custom_target(java_native_deploy
  COMMAND ${MAVEN_EXECUTABLE} deploy
  WORKING_DIRECTORY ${JAVA_NATIVE_PROJECT_DIR})
add_dependencies(java_native_deploy java_native_install)

##########################
##  Java Maven Package  ##
##########################
file(MAKE_DIRECTORY ${JAVA_PROJECT_DIR}/${JAVA_SRC_PATH})

if(UNIVERSAL_JAVA_PACKAGE)
  configure_file(
    ${PROJECT_SOURCE_DIR}/ortools/java/pom-full.xml.in
    ${JAVA_PROJECT_DIR}/pom.xml
    @ONLY)
else()
  configure_file(
    ${PROJECT_SOURCE_DIR}/ortools/java/pom-local.xml.in
    ${JAVA_PROJECT_DIR}/pom.xml
    @ONLY)
endif()

file(GLOB_RECURSE java_files RELATIVE ${PROJECT_SOURCE_DIR}/ortools/java
  "ortools/java/*.java")
#message(WARNING "list: ${java_files}")
set(JAVA_SRCS)
foreach(JAVA_FILE IN LISTS java_files)
  #message(STATUS "java: ${JAVA_FILE}")
  set(JAVA_OUT ${JAVA_PROJECT_DIR}/src/main/java/${JAVA_FILE})
  #message(STATUS "java out: ${JAVA_OUT}")
  add_custom_command(
    OUTPUT ${JAVA_OUT}
    COMMAND ${CMAKE_COMMAND} -E copy
      ${PROJECT_SOURCE_DIR}/ortools/java/${JAVA_FILE}
      ${JAVA_OUT}
    DEPENDS ${PROJECT_SOURCE_DIR}/ortools/java/${JAVA_FILE}
    COMMENT "Copy Java file ${JAVA_FILE}"
    VERBATIM)
  list(APPEND JAVA_SRCS ${JAVA_OUT})
endforeach()

get_property(_java_staged_files GLOBAL PROPERTY ORTOOLS_JAVA_STAGED_FILES)

add_custom_command(
  OUTPUT ${JAVA_PROJECT_DIR}/timestamp
  COMMAND ${MAVEN_EXECUTABLE} install -B
    -DMaven.javadoc.skip=true
    $<$<BOOL:${SKIP_GPG}>:-Dgpg.skip=true>
  COMMAND ${CMAKE_COMMAND} -E touch ${JAVA_PROJECT_DIR}/timestamp
  DEPENDS
    ${JAVA_PROJECT_DIR}/pom.xml
    ${JAVA_SRCS}
    ${_java_staged_files}
    Java${PROJECT_NAME}_proto
    ${JAVA_NATIVE_PROJECT_DIR}/timestamp
    java_native_install
  BYPRODUCTS
    ${JAVA_PROJECT_DIR}/target
  COMMENT "Generate Java package ${JAVA_PROJECT} (${JAVA_PROJECT_DIR}/timestamp)"
  WORKING_DIRECTORY ${JAVA_PROJECT_DIR})

add_custom_target(java_install ALL
  DEPENDS
    ${JAVA_PROJECT_DIR}/timestamp
  WORKING_DIRECTORY ${JAVA_PROJECT_DIR})

add_custom_target(java_package
  COMMAND ${MAVEN_EXECUTABLE} package -B $<$<BOOL:${BUILD_FAT_JAR}>:-Dfatjar=true>
  WORKING_DIRECTORY ${JAVA_PROJECT_DIR})
add_dependencies(java_package java_install)

add_custom_target(java_deploy
  COMMAND ${MAVEN_EXECUTABLE} deploy
  WORKING_DIRECTORY ${JAVA_PROJECT_DIR})
add_dependencies(java_deploy java_install)

##########################
##  Java Maven Warm-up  ##
##########################
# Pre-populate the shared local Maven repository sequentially before parallel
# Java test, sample, or example builds and CTest runs start. Older Maven
# releases (e.g. 3.6.x) lack multi-process file locking on -Dmaven.repo.local,
# so concurrent downloads race on *.pom.part files.
function(_add_java_maven_warmup)
  set(WARMUP_DIR ${PROJECT_BINARY_DIR}/java/maven_warmup)
  set(WARMUP_COMMANDS)
  set(WARMUP_DEPENDS java_install)
  set(WARMUP_BYPRODUCTS)

  if(BUILD_JAVA_TESTING)
    set(TEST_WARMUP_DIR ${WARMUP_DIR}/test)
    set(JAVA_TEST_PROJECT "ortools-maven-warmup-test")
    set(JAVA_TEST_ARGLINE "")
    configure_file(
      ${PROJECT_SOURCE_DIR}/ortools/java/pom-test.xml.in
      ${TEST_WARMUP_DIR}/pom.xml
      @ONLY)
    set(WARMUP_TEST_JAVA ${TEST_WARMUP_DIR}/${JAVA_TEST_PATH}/WarmupTest.java)
    set(WARMUP_TEST_CONTENT
      "package ${JAVA_PACKAGE};\n\nimport org.junit.jupiter.api.Test;\n\npublic final class WarmupTest {\n  @Test\n  public void warmup() {}\n}\n")
    set(WRITE_TEST_JAVA TRUE)
    if(EXISTS "${WARMUP_TEST_JAVA}")
      file(READ "${WARMUP_TEST_JAVA}" EXISTING_CONTENT)
      if(EXISTING_CONTENT STREQUAL "${WARMUP_TEST_CONTENT}")
        set(WRITE_TEST_JAVA FALSE)
      endif()
    endif()
    if(WRITE_TEST_JAVA)
      file(WRITE "${WARMUP_TEST_JAVA}" "${WARMUP_TEST_CONTENT}")
    endif()
    list(APPEND WARMUP_COMMANDS
      COMMAND ${MAVEN_EXECUTABLE} -f "${TEST_WARMUP_DIR}/pom.xml" test -B)
    list(APPEND WARMUP_DEPENDS
      ${TEST_WARMUP_DIR}/pom.xml
      ${WARMUP_TEST_JAVA})
    list(APPEND WARMUP_BYPRODUCTS ${TEST_WARMUP_DIR}/target)
  endif()

  if(BUILD_JAVA_SAMPLES OR BUILD_JAVA_EXAMPLES)
    set(SAMPLE_WARMUP_DIR ${WARMUP_DIR}/sample)
    set(JAVA_SAMPLE_PROJECT "ortools-maven-warmup-sample")
    set(JAVA_MAIN_CLASS "${JAVA_PACKAGE}.WarmupMain")
    configure_file(
      ${PROJECT_SOURCE_DIR}/ortools/java/pom-sample.xml.in
      ${SAMPLE_WARMUP_DIR}/pom.xml
      @ONLY)
    set(WARMUP_MAIN_JAVA ${SAMPLE_WARMUP_DIR}/${JAVA_SRC_PATH}/WarmupMain.java)
    set(WARMUP_MAIN_CONTENT
      "package ${JAVA_PACKAGE};\n\npublic final class WarmupMain {\n  public static void main(String[] args) {}\n}\n")
    set(WRITE_MAIN_JAVA TRUE)
    if(EXISTS "${WARMUP_MAIN_JAVA}")
      file(READ "${WARMUP_MAIN_JAVA}" EXISTING_CONTENT)
      if(EXISTING_CONTENT STREQUAL "${WARMUP_MAIN_CONTENT}")
        set(WRITE_MAIN_JAVA FALSE)
      endif()
    endif()
    if(WRITE_MAIN_JAVA)
      file(WRITE "${WARMUP_MAIN_JAVA}" "${WARMUP_MAIN_CONTENT}")
    endif()
    if(BUILD_JAVA_TESTING)
      list(APPEND WARMUP_COMMANDS
        COMMAND ${MAVEN_EXECUTABLE} -f "${SAMPLE_WARMUP_DIR}/pom.xml" compile exec:java -B)
    else()
      list(APPEND WARMUP_COMMANDS
        COMMAND ${MAVEN_EXECUTABLE} -f "${SAMPLE_WARMUP_DIR}/pom.xml" compile -B)
    endif()
    list(APPEND WARMUP_DEPENDS
      ${SAMPLE_WARMUP_DIR}/pom.xml
      ${WARMUP_MAIN_JAVA})
    list(APPEND WARMUP_BYPRODUCTS ${SAMPLE_WARMUP_DIR}/target)
  endif()

  if(WARMUP_COMMANDS)
    add_custom_command(
      OUTPUT ${WARMUP_DIR}/timestamp
      ${WARMUP_COMMANDS}
      COMMAND ${CMAKE_COMMAND} -E touch ${WARMUP_DIR}/timestamp
      DEPENDS ${WARMUP_DEPENDS}
      BYPRODUCTS ${WARMUP_BYPRODUCTS}
      COMMENT "Pre-warming Maven repository for Java tests and samples (${WARMUP_DIR}/timestamp)"
      WORKING_DIRECTORY ${WARMUP_DIR}
      VERBATIM)
    add_custom_target(java_maven_warmup
      DEPENDS ${WARMUP_DIR}/timestamp
      WORKING_DIRECTORY ${WARMUP_DIR})
  else()
    add_custom_target(java_maven_warmup
      DEPENDS java_install)
  endif()
endfunction()
_add_java_maven_warmup()

#################
##  Java Test  ##
#################
if(BUILD_JAVA_TESTING)
  add_subdirectory(ortools/javatests/com/google/ortools javatests/ortools)
endif()

###############
## Doc rules ##
###############
if(BUILD_JAVA_DOC)
  # add a target to generate API documentation with Doxygen
  find_package(Doxygen)
  if(DOXYGEN_FOUND)
    configure_file(${PROJECT_SOURCE_DIR}/ortools/java/Doxyfile.in ${PROJECT_BINARY_DIR}/java/Doxyfile @ONLY)
    file(DOWNLOAD
      https://raw.githubusercontent.com/jothepro/doxygen-awesome-css/v2.3.4/doxygen-awesome.css
      ${PROJECT_BINARY_DIR}/java/doxygen-awesome.css
      SHOW_PROGRESS
    )
    add_custom_target(${PROJECT_NAME}_java_doc ALL
      #COMMAND ${CMAKE_COMMAND} -E rm -rf ${PROJECT_BINARY_DIR}/docs/java
      COMMAND ${CMAKE_COMMAND} -E make_directory ${PROJECT_BINARY_DIR}/docs/java
      COMMAND ${DOXYGEN_EXECUTABLE} ${PROJECT_BINARY_DIR}/java/Doxyfile
      DEPENDS
        java_package
        ${PROJECT_BINARY_DIR}/java/Doxyfile
        ${PROJECT_BINARY_DIR}/java/doxygen-awesome.css
        ${PROJECT_SOURCE_DIR}/ortools/doxygen/header.html
        ${PROJECT_SOURCE_DIR}/ortools/doxygen/DoxygenLayout.xml
        ${PROJECT_SOURCE_DIR}/ortools/java/stylesheet.css
      WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}
      COMMENT "Generating Java API documentation with Doxygen"
      VERBATIM)
  else()
    message(WARNING "cmd `doxygen` not found, Java doc generation is disable!")
  endif()

  # Java doc
  find_program(JAR_PRG NAMES jar)
  if (JAR_PRG)
    file(MAKE_DIRECTORY ${PROJECT_BINARY_DIR}/docs/javadoc)
    add_custom_target(${PROJECT_NAME}_javadoc_doc ALL
      #COMMAND ${CMAKE_COMMAND} -E rm -rf ${PROJECT_BINARY_DIR}/docs/javadoc
      #COMMAND ${CMAKE_COMMAND} -E make_directory ${PROJECT_BINARY_DIR}/docs/javadoc
      COMMAND jar xvf
      "${PROJECT_BINARY_DIR}/java/ortools-java/target/ortools-java-${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}.${PROJECT_VERSION_PATCH}-javadoc.jar"
      DEPENDS
        java_package
        ${PROJECT_BINARY_DIR}/docs/javadoc
      WORKING_DIRECTORY ${PROJECT_BINARY_DIR}/docs/javadoc
      COMMENT "Generating Java API documentation with Doxygen"
      VERBATIM)
  else()
    message(WARNING "cmd `jar` not found, Javadoc doc generation is disable!")
  endif()
endif()

####################
##  Java Example  ##
####################
# add_java_example()
# CMake function to generate and build java example.
# Parameters:
#  FILE_NAME: the Java filename
#  COMPONENT_NAME: name of the example/ subdir where the example is located
#  note: automatically determined if located in examples/<component>/
#  [DISABLED]: register the CTest entry as DISABLED
# e.g.:
# add_java_example(
#   FILE_NAME
#     ${PROJECT_SOURCE_DIR}/examples/foo/Bar.java
#   COMPONENT_NAME
#     foo
# )
function(add_java_example)
  set(options "DISABLED")
  set(oneValueArgs FILE_NAME COMPONENT_NAME)
  set(multiValueArgs "")
  cmake_parse_arguments(EXAMPLE
    "${options}"
    "${oneValueArgs}"
    "${multiValueArgs}"
    ${ARGN}
  )
  if(NOT EXAMPLE_FILE_NAME)
    message(FATAL_ERROR "no FILE_NAME provided")
  endif()
  get_filename_component(EXAMPLE_NAME ${EXAMPLE_FILE_NAME} NAME_WE)

  message(STATUS "Configuring example ${EXAMPLE_FILE_NAME} ...")

  if(NOT EXAMPLE_COMPONENT_NAME)
    # sample is located in examples/<component_name>/
    get_filename_component(COMPONENT_DIR ${EXAMPLE_FILE_NAME} DIRECTORY)
    get_filename_component(COMPONENT_NAME ${COMPONENT_DIR} NAME)
  else()
    set(COMPONENT_NAME ${EXAMPLE_COMPONENT_NAME})
  endif()

  set(JAVA_EXAMPLE_DIR ${PROJECT_BINARY_DIR}/java/${COMPONENT_NAME}/${EXAMPLE_NAME})
  message(STATUS "build path: ${JAVA_EXAMPLE_DIR}")

  add_custom_command(
    OUTPUT ${JAVA_EXAMPLE_DIR}/${JAVA_SRC_PATH}/${COMPONENT_NAME}/${EXAMPLE_NAME}.java
    COMMAND ${CMAKE_COMMAND} -E make_directory
      ${JAVA_EXAMPLE_DIR}/${JAVA_SRC_PATH}/${COMPONENT_NAME}
    COMMAND ${CMAKE_COMMAND} -E copy
      ${EXAMPLE_FILE_NAME}
      ${JAVA_EXAMPLE_DIR}/${JAVA_SRC_PATH}/${COMPONENT_NAME}/
    MAIN_DEPENDENCY ${EXAMPLE_FILE_NAME}
    VERBATIM
  )

  string(TOLOWER ${EXAMPLE_NAME} JAVA_SAMPLE_PROJECT)
  set(JAVA_MAIN_CLASS
    "${JAVA_PACKAGE}.${COMPONENT_NAME}.${EXAMPLE_NAME}")
  configure_file(
    ${PROJECT_SOURCE_DIR}/ortools/java/pom-sample.xml.in
    ${JAVA_EXAMPLE_DIR}/pom.xml
    @ONLY)

  add_custom_command(
    OUTPUT ${JAVA_EXAMPLE_DIR}/timestamp
    COMMAND ${MAVEN_EXECUTABLE} compile -B
    COMMAND ${CMAKE_COMMAND} -E touch ${JAVA_EXAMPLE_DIR}/timestamp
    DEPENDS
      ${JAVA_EXAMPLE_DIR}/pom.xml
      ${JAVA_EXAMPLE_DIR}/${JAVA_SRC_PATH}/${COMPONENT_NAME}/${EXAMPLE_NAME}.java
      java_maven_warmup
    BYPRODUCTS
      ${JAVA_EXAMPLE_DIR}/target
    COMMENT "Compiling Java ${COMPONENT_NAME}/${EXAMPLE_NAME}.java (${JAVA_EXAMPLE_DIR}/timestamp)"
    WORKING_DIRECTORY ${JAVA_EXAMPLE_DIR})

  add_custom_target(java_${COMPONENT_NAME}_${EXAMPLE_NAME} ALL
    DEPENDS
      ${JAVA_EXAMPLE_DIR}/timestamp
    WORKING_DIRECTORY ${JAVA_EXAMPLE_DIR})

  if(BUILD_JAVA_TESTING)
    add_test(
      NAME java_${COMPONENT_NAME}_${EXAMPLE_NAME}
      COMMAND ${MAVEN_EXECUTABLE} exec:java
      WORKING_DIRECTORY ${JAVA_EXAMPLE_DIR})
    if(EXAMPLE_DISABLED)
      set_tests_properties(java_${COMPONENT_NAME}_${EXAMPLE_NAME}
        PROPERTIES DISABLED TRUE)
    endif()
  endif()
  message(STATUS "Configuring example ${EXAMPLE_FILE_NAME} ...DONE")
endfunction()
