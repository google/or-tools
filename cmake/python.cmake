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

if(NOT BUILD_PYTHON)
  return()
endif()

# see: https://packaging.python.org/en/latest/specifications/version-specifiers/
if(RELEASE)
  set(PYTHON_RELEASE "")
else()
  set(PYTHON_RELEASE "rc${RC_VERSION}")
endif()

# Use latest Python3 module (3.18)
cmake_minimum_required(VERSION 3.18)

if(NOT TARGET ${PROJECT_NAMESPACE}::ortools)
  message(FATAL_ERROR "Python: missing ortools TARGET")
endif()

# Find Python 3
find_package(Python3 REQUIRED COMPONENTS Interpreter Development.Module)

# Find if the python module is available,
# otherwise install it (PACKAGE_NAME) to the Python3 user install directory.
# If CMake option FETCH_PYTHON_DEPS is OFF then issue a fatal error instead.
# e.g
# search_python_module(
#   NAME
#     mypy_protobuf
#   PACKAGE
#     mypy-protobuf
#   NO_VERSION
# )
function(search_python_module)
  set(options NO_VERSION)
  set(oneValueArgs NAME PACKAGE)
  set(multiValueArgs "")
  cmake_parse_arguments(MODULE
    "${options}"
    "${oneValueArgs}"
    "${multiValueArgs}"
    ${ARGN}
  )
  message(STATUS "Searching python module: \"${MODULE_NAME}\"")
  if(${MODULE_NO_VERSION})
    execute_process(
      COMMAND ${Python3_EXECUTABLE} -c "import ${MODULE_NAME}"
      RESULT_VARIABLE _RESULT
      ERROR_QUIET
      OUTPUT_STRIP_TRAILING_WHITESPACE
    )
    set(MODULE_VERSION "unknown")
  else()
    execute_process(
      COMMAND ${Python3_EXECUTABLE} -c "import ${MODULE_NAME}; print(${MODULE_NAME}.__version__)"
      RESULT_VARIABLE _RESULT
      OUTPUT_VARIABLE MODULE_VERSION
      ERROR_QUIET
      OUTPUT_STRIP_TRAILING_WHITESPACE
    )
  endif()
  if(${_RESULT} STREQUAL "0")
    message(STATUS "Found python module: \"${MODULE_NAME}\" (found version \"${MODULE_VERSION}\")")
  else()
    if(FETCH_PYTHON_DEPS)
      message(WARNING "Can't find python module: \"${MODULE_NAME}\", install it using pip...")
      execute_process(
        COMMAND ${Python3_EXECUTABLE} -m pip install --user ${MODULE_PACKAGE}
        OUTPUT_STRIP_TRAILING_WHITESPACE
        COMMAND_ERROR_IS_FATAL ANY
      )
    else()
      message(FATAL_ERROR "Can't find python module: \"${MODULE_NAME}\", please install it using your system package manager.")
    endif()
  endif()
endfunction()

# Find if a python builtin module is available.
# e.g
# search_python_internal_module(
#   NAME
#     mypy_protobuf
# )
function(search_python_internal_module)
  set(options "")
  set(oneValueArgs NAME)
  set(multiValueArgs "")
  cmake_parse_arguments(MODULE
    "${options}"
    "${oneValueArgs}"
    "${multiValueArgs}"
    ${ARGN}
  )
  message(STATUS "Searching python module: \"${MODULE_NAME}\"")
  execute_process(
    COMMAND ${Python3_EXECUTABLE} -c "import ${MODULE_NAME}"
    RESULT_VARIABLE _RESULT
    ERROR_QUIET
    OUTPUT_STRIP_TRAILING_WHITESPACE
    )
  if(${_RESULT} STREQUAL "0")
    message(STATUS "Found python internal module: \"${MODULE_NAME}\"")
  else()
    message(FATAL_ERROR "Can't find python internal module \"${MODULE_NAME}\", please install it using your system package manager.")
  endif()
endfunction()

##################
##  PROTO FILE  ##
##################
# Generate Protobuf py sources with mypy support
search_python_module(
  NAME mypy_protobuf
  PACKAGE mypy-protobuf
  NO_VERSION)
include(generated/protos)
set(PROTO_PYS)
set(PROTO_MYPYS)
foreach(PROTO_FILE IN LISTS ORTOOLS_PYTHON_PROTOS)
  #message(STATUS "protoc proto(py): ${PROTO_FILE}")
  get_filename_component(PROTO_DIR ${PROTO_FILE} DIRECTORY)
  get_filename_component(PROTO_NAME ${PROTO_FILE} NAME_WE)
  set(PROTO_PY ${PROJECT_BINARY_DIR}/python/${PROTO_DIR}/${PROTO_NAME}_pb2.py)
  set(PROTO_MYPY ${PROJECT_BINARY_DIR}/python/${PROTO_DIR}/${PROTO_NAME}_pb2.pyi)
  #message(STATUS "protoc(py) py: ${PROTO_PY}")
  #message(STATUS "protoc(py) mypy: ${PROTO_MYPY}")
  add_custom_command(
    OUTPUT ${PROTO_PY} ${PROTO_MYPY}
    COMMAND ${PROTOC_PRG}
    "--proto_path=${PROJECT_SOURCE_DIR}"
    ${PROTO_DIRS}
    "--python_out=${PROJECT_BINARY_DIR}/python"
    "--mypy_out=${PROJECT_BINARY_DIR}/python"
    ${PROTO_FILE}
    DEPENDS ${PROJECT_SOURCE_DIR}/${PROTO_FILE} ${PROTOC_PRG}
    COMMENT "Generate Python 3 protocol buffer for ${PROTO_FILE}"
    VERBATIM)
  list(APPEND PROTO_PYS ${PROTO_PY})
  list(APPEND PROTO_MYPYS ${PROTO_MYPY})
endforeach()
add_custom_target(Py${PROJECT_NAME}_proto
  DEPENDS
    ${PROTO_PYS}
    ${PROTO_MYPYS})

###################
##  Python Test  ##
###################
if(BUILD_VENV)
  search_python_module(NAME virtualenv PACKAGE virtualenv)
  # venv not working on github runners
  # search_python_internal_module(NAME venv)
  # Testing using a vitual environment
  set(VENV_EXECUTABLE ${Python3_EXECUTABLE} -m virtualenv)
  #set(VENV_EXECUTABLE ${Python3_EXECUTABLE} -m venv)
  set(VENV_DIR ${CMAKE_CURRENT_BINARY_DIR}/python/venv)
  if(WIN32)
    set(VENV_Python3_EXECUTABLE ${VENV_DIR}/Scripts/python.exe)
  else()
    set(VENV_Python3_EXECUTABLE ${VENV_DIR}/bin/python)
  endif()
endif()

# add_python_test()
# CMake function to generate and build python test.
# Parameters:
#  FILE_NAME: the python filename
#  COMPONENT_NAME: name of the ortools/ subdir where the test is located
#  note: automatically determined if located in ortools/<component>/python/
#  [DISABLED]: register the CTest entry as DISABLED
# e.g.:
# add_python_test(
#   FILE_NAME
#     ${PROJECT_SOURCE_DIR}/ortools/foo/python/bar_test.py
#   COMPONENT_NAME
#     foo
# )
function(add_python_test)
  set(options "DISABLED")
  set(oneValueArgs FILE_NAME COMPONENT_NAME)
  set(multiValueArgs "")
  cmake_parse_arguments(TEST
    "${options}"
    "${oneValueArgs}"
    "${multiValueArgs}"
    ${ARGN}
  )
  if(NOT TEST_FILE_NAME)
    message(FATAL_ERROR "no FILE_NAME provided")
  endif()
  get_filename_component(TEST_NAME ${TEST_FILE_NAME} NAME_WE)

  message(STATUS "Configuring test ${TEST_FILE_NAME} ...")

  if(NOT TEST_COMPONENT_NAME)
    # test is located in ortools/<component_name>/python/
    get_filename_component(WRAPPER_DIR ${TEST_FILE_NAME} DIRECTORY)
    get_filename_component(COMPONENT_DIR ${WRAPPER_DIR} DIRECTORY)
    get_filename_component(COMPONENT_NAME ${COMPONENT_DIR} NAME)
  else()
    set(COMPONENT_NAME ${TEST_COMPONENT_NAME})
  endif()

  if(BUILD_PYTHON_TESTING)
    add_test(
      NAME python_${COMPONENT_NAME}_${TEST_NAME}
      COMMAND ${VENV_Python3_EXECUTABLE} -m pytest ${TEST_FILE_NAME}
      WORKING_DIRECTORY ${VENV_DIR})
    if(TEST_DISABLED)
      set_tests_properties(python_${COMPONENT_NAME}_${TEST_NAME}
        PROPERTIES DISABLED TRUE)
    endif()
  endif()
  message(STATUS "Configuring test ${TEST_FILE_NAME} ...DONE")
endfunction()

#####################
##  Python Sample  ##
#####################
# add_python_sample()
# CMake function to generate and build python sample.
# Parameters:
#  FILE_NAME: the Python filename
#  COMPONENT_NAME: name of the ortools/ subdir where the test is located
#  note: automatically determined if located in ortools/<component>/samples/
#  [DISABLED]: register the CTest entry as DISABLED
# e.g.:
# add_python_sample(
#   FILE_NAME
#     ${PROJECT_SOURCE_DIR}/ortools/foo/sample/bar.py
#   COMPONENT_NAME
#     foo
# )
function(add_python_sample)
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
    # sample is located in ortools/<component_name>/sample/
    get_filename_component(SAMPLE_DIR ${SAMPLE_FILE_NAME} DIRECTORY)
    get_filename_component(COMPONENT_DIR ${SAMPLE_DIR} DIRECTORY)
    get_filename_component(COMPONENT_NAME ${COMPONENT_DIR} NAME)
  else()
    set(COMPONENT_NAME ${SAMPLE_COMPONENT_NAME})
  endif()

  if(BUILD_PYTHON_TESTING)
    add_test(
      NAME python_${COMPONENT_NAME}_${SAMPLE_NAME}
      COMMAND ${VENV_Python3_EXECUTABLE} ${SAMPLE_FILE_NAME}
      WORKING_DIRECTORY ${VENV_DIR})
    if(SAMPLE_DISABLED)
      set_tests_properties(python_${COMPONENT_NAME}_${SAMPLE_NAME}
        PROPERTIES DISABLED TRUE)
    endif()
  endif()
  message(STATUS "Configuring sample ${SAMPLE_FILE_NAME} ...DONE")
endfunction()

#######################
##  PYTHON WRAPPERS  ##
#######################
set(PYTHON_PROJECT ${PROJECT_NAME})
message(STATUS "Python project: ${PYTHON_PROJECT}")
set(PYTHON_PROJECT_DIR ${PROJECT_BINARY_DIR}/python/${PYTHON_PROJECT})
message(STATUS "Python project build path: ${PYTHON_PROJECT_DIR}")

# Register a Python package directory (relative to `${PROJECT_BINARY_DIR}/python`)
# and all of its ancestor directories so `__init__.py` files are generated
# automatically for `setuptools.find_packages()`.
function(_ortools_register_python_dir rel_dir)
  set(_cur "${rel_dir}")
  while(_cur AND NOT _cur STREQUAL "." AND NOT _cur STREQUAL "/")
    get_property(_dirs GLOBAL PROPERTY ORTOOLS_PYTHON_INIT_DIRS)
    if(NOT _cur IN_LIST _dirs)
      set_property(GLOBAL APPEND PROPERTY ORTOOLS_PYTHON_INIT_DIRS "${_cur}")
    endif()
    cmake_path(GET _cur PARENT_PATH _parent)
    if(_parent STREQUAL _cur)
      break()
    endif()
    set(_cur "${_parent}")
  endwhile()
endfunction()

# ortools_python_copy()
# Stages pure-Python (`.py`) or stub (`.pyi`) files into
# `${PYTHON_PROJECT_DIR}/${DESTINATION}` and registers the directory for
# `__init__.py` generation.
function(ortools_python_copy)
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
    message(FATAL_ERROR "ortools_python_copy: no DESTINATION provided")
  endif()
  _ortools_register_python_dir("${PYTHON_PROJECT}/${COPY_DESTINATION}")
  foreach(_src IN LISTS COPY_FILES)
    cmake_path(GET _src FILENAME _name)
    set(_dst "${PYTHON_PROJECT_DIR}/${COPY_DESTINATION}/${_name}")
    configure_file("${_src}" "${_dst}" COPYONLY)
    set_property(GLOBAL APPEND PROPERTY ORTOOLS_PYTHON_STAGED_FILES "${_dst}")
  endforeach()
endfunction()

# ortools_python_extension()
# Builds a pybind11 extension module, configures RPATH relative to
# `${PYTHON_PROJECT}/${PACKAGE}`, and registers it for wheel staging and
# optional stubgen.
function(ortools_python_extension)
  set(options "TESTING;NO_STUBGEN")
  set(oneValueArgs NAME OUTPUT_NAME PACKAGE)
  set(multiValueArgs SOURCES LINK_LIBRARIES COMPILE_OPTIONS)
  cmake_parse_arguments(EXT
    "${options}"
    "${oneValueArgs}"
    "${multiValueArgs}"
    ${ARGN}
  )
  if(NOT EXT_NAME OR NOT EXT_OUTPUT_NAME OR NOT EXT_PACKAGE)
    message(FATAL_ERROR "ortools_python_extension: NAME, OUTPUT_NAME, and PACKAGE are required")
  endif()
  if(EXT_TESTING AND NOT BUILD_PYTHON_TESTING)
    return()
  endif()

  pybind11_add_module(${EXT_NAME} MODULE ${EXT_SOURCES})
  set_target_properties(${EXT_NAME} PROPERTIES
    LIBRARY_OUTPUT_NAME "${EXT_OUTPUT_NAME}")

  string(REPLACE "/" ";" _pkg_segs "${EXT_PACKAGE}")
  set(_rel_root "..")
  foreach(_seg IN LISTS _pkg_segs)
    string(APPEND _rel_root "/..")
  endforeach()
  # note: macOS is APPLE and also UNIX !
  if(APPLE)
    set_target_properties(${EXT_NAME} PROPERTIES
      SUFFIX ".so"
      INSTALL_RPATH "@loader_path;@loader_path/${_rel_root}/${PYTHON_PROJECT}/.libs;@loader_path/${_rel_root}/pybind11_abseil")
  elseif(UNIX)
    set_target_properties(${EXT_NAME} PROPERTIES
      INSTALL_RPATH "$ORIGIN:$ORIGIN/${_rel_root}/${PYTHON_PROJECT}/.libs:$ORIGIN/${_rel_root}/pybind11_abseil")
  endif()

  target_include_directories(${EXT_NAME} PRIVATE
    ${PROJECT_SOURCE_DIR}
    ${PROJECT_BINARY_DIR})
  if(DEFINED protobuf_SOURCE_DIR)
    target_include_directories(${EXT_NAME} PRIVATE ${protobuf_SOURCE_DIR})
  endif()
  if(EXT_COMPILE_OPTIONS)
    target_compile_options(${EXT_NAME} PRIVATE ${EXT_COMPILE_OPTIONS})
  endif()
  target_link_libraries(${EXT_NAME} PRIVATE
    ${PROJECT_NAMESPACE}::ortools
    ${EXT_LINK_LIBRARIES})
  add_library(${PROJECT_NAMESPACE}::${EXT_NAME} ALIAS ${EXT_NAME})

  _ortools_register_python_dir("${PYTHON_PROJECT}/${EXT_PACKAGE}")
  set_property(GLOBAL APPEND PROPERTY ORTOOLS_PYTHON_EXTENSIONS
    "${EXT_NAME}|${PYTHON_PROJECT}/${EXT_PACKAGE}")
  if(NOT EXT_TESTING AND NOT EXT_NO_STUBGEN)
    string(REPLACE "/" "." _pkg_dotted "${EXT_PACKAGE}")
    set_property(GLOBAL APPEND PROPERTY ORTOOLS_PYTHON_STUB_MODULES
      "${PYTHON_PROJECT}.${_pkg_dotted}.${EXT_OUTPUT_NAME}")
  endif()
endfunction()

# ortools_codegen_py_library()
# Keep in sync with `or_codegen_py_library` in `bazel/or_codegen_rules.bzl`.
# Generates a single Python module into
# `${PYTHON_PROJECT_DIR}/${PACKAGE}/${OUTPUT}` by redirecting a codegen tool's
# stdout and registers it for `__init__.py` generation and wheel staging.
function(ortools_codegen_py_library)
  set(options "")
  set(oneValueArgs PACKAGE OUTPUT TOOL)
  set(multiValueArgs ARGS)
  cmake_parse_arguments(GEN
    "${options}"
    "${oneValueArgs}"
    "${multiValueArgs}"
    ${ARGN}
  )
  if(NOT GEN_PACKAGE OR NOT GEN_OUTPUT OR NOT GEN_TOOL)
    message(FATAL_ERROR "ortools_codegen_py_library: PACKAGE, OUTPUT, and TOOL are required")
  endif()

  _ortools_register_python_dir("${PYTHON_PROJECT}/${GEN_PACKAGE}")
  set(_out_dir "${PYTHON_PROJECT_DIR}/${GEN_PACKAGE}")
  set(_out "${_out_dir}/${GEN_OUTPUT}")
  add_custom_command(
    OUTPUT "${_out}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${_out_dir}"
    COMMAND $<TARGET_FILE:${GEN_TOOL}> ${GEN_ARGS} > "${_out}"
    DEPENDS ${GEN_TOOL}
    COMMENT "Generate ${GEN_PACKAGE}/${GEN_OUTPUT}"
    VERBATIM)
  set_property(GLOBAL APPEND PROPERTY ORTOOLS_PYTHON_STAGED_FILES "${_out}")
endfunction()

# ortools_pybind_proto_library()
# Keep in sync with `or_pybind_proto_library` in `bazel/or_codegen_rules.bzl`.
# Emits a proto descriptor set with protoc, invokes `gen_proto_pybind11` to
# generate `<OUTPUT_BASE>.{h,cc}`, and compiles them into a STATIC library.
function(ortools_pybind_proto_library)
  set(options "INCLUDE_IMPORTS")
  set(oneValueArgs NAME OUTPUT_BASE PROTO TOOL WRAPPER_NAME NAMESPACE)
  set(multiValueArgs ROOTS LINK_LIBRARIES)
  cmake_parse_arguments(GEN
    "${options}"
    "${oneValueArgs}"
    "${multiValueArgs}"
    ${ARGN}
  )
  if(NOT GEN_NAME OR NOT GEN_OUTPUT_BASE OR NOT GEN_PROTO OR NOT GEN_TOOL
     OR NOT GEN_WRAPPER_NAME OR NOT GEN_NAMESPACE OR NOT GEN_ROOTS)
    message(FATAL_ERROR
      "ortools_pybind_proto_library: NAME, OUTPUT_BASE, PROTO, TOOL, WRAPPER_NAME, NAMESPACE, and ROOTS are required")
  endif()

  cmake_path(GET GEN_OUTPUT_BASE PARENT_PATH _out_dir)
  set(_desc "${GEN_OUTPUT_BASE}-descriptor-set.proto.bin")
  set(_hdr "${GEN_OUTPUT_BASE}.h")
  set(_src "${GEN_OUTPUT_BASE}.cc")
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
  add_custom_command(
    OUTPUT "${_hdr}" "${_src}"
    COMMAND $<TARGET_FILE:${GEN_TOOL}>
      "--name=${GEN_WRAPPER_NAME}"
      "--namespace_name=${GEN_NAMESPACE}"
      "--roots=${_roots}"
      "--descriptor_set=${_desc}"
      "--output_filebase=${GEN_OUTPUT_BASE}"
    DEPENDS ${GEN_TOOL} "${_desc}"
    COMMENT "Generate C++ ${GEN_OUTPUT_BASE}.{h,cc}"
    VERBATIM)

  add_custom_target(${GEN_NAME}_gen DEPENDS "${_hdr}" "${_src}")
  # Omit TESTING: callers live under `if(BUILD_PYTHON_TESTING)`, whereas
  # ortools_cxx_library's TESTING flag gates on BUILD_CXX_TESTING.
  ortools_cxx_library(
    NAME ${GEN_NAME}
    TYPE STATIC
    SOURCES "${_hdr}" "${_src}"
    LINK_LIBRARIES ${GEN_LINK_LIBRARIES}
    NO_INSTALL)
  add_dependencies(${GEN_NAME} ${GEN_NAME}_gen)
endfunction()

# Recursively collects in-tree Abseil SHARED_LIBRARY targets transitively linked
# by the given root targets.
function(_ortools_collect_absl_shared_libs out_var)
  set(_queue ${ARGN})
  set(_visited "")
  set(_shared "")
  while(_queue)
    list(POP_FRONT _queue _item)
    set(_skip FALSE)
    set(_prev "")
    while(NOT _item STREQUAL _prev)
      set(_prev "${_item}")
      if(_item MATCHES "^\\$<\\$<BOOL:([^>]*)>:(.+)>$")
        set(_cond "${CMAKE_MATCH_1}")
        if(_cond)
          set(_item "${CMAKE_MATCH_2}")
        else()
          set(_skip TRUE)
          break()
        endif()
      else()
        string(REGEX REPLACE "^\\$<(LINK_ONLY|BUILD_INTERFACE|TARGET_NAME_IF_EXISTS):(.+)>$" "\\2" _item "${_item}")
      endif()
    endwhile()
    if(_skip OR NOT TARGET "${_item}")
      continue()
    endif()
    get_target_property(_aliased "${_item}" ALIASED_TARGET)
    if(_aliased)
      set(_item "${_aliased}")
    endif()
    if(_item IN_LIST _visited)
      continue()
    endif()
    list(APPEND _visited "${_item}")
    get_target_property(_type "${_item}" TYPE)
    get_target_property(_imported "${_item}" IMPORTED)
    if(_type STREQUAL "SHARED_LIBRARY" AND NOT _imported)
      get_target_property(_out_name "${_item}" OUTPUT_NAME)
      if(_out_name MATCHES "^absl_")
        list(APPEND _shared "${_item}")
      endif()
    endif()
    set(_props INTERFACE_LINK_LIBRARIES)
    if(NOT _type STREQUAL "INTERFACE_LIBRARY")
      list(APPEND _props LINK_LIBRARIES)
    endif()
    foreach(_prop IN LISTS _props)
      get_target_property(_deps "${_item}" "${_prop}")
      if(_deps)
        list(APPEND _queue ${_deps})
      endif()
    endforeach()
  endwhile()
  list(SORT _shared)
  set(${out_var} "${_shared}" PARENT_SCOPE)
endfunction()

# Pybind11 wrap all libraries
foreach(SUBPROJECT IN ITEMS
 util
 init
 algorithms
 graph
 linear_solver
 ${PDLP_DIR}
 constraint_solver
 routing
 sat
 scheduling
 set_cover)
  add_subdirectory(ortools/${SUBPROJECT}/python)
endforeach()

if(BUILD_MATH_OPT)
  add_subdirectory(ortools/math_opt/core/python)
  add_subdirectory(ortools/math_opt/elemental/python)
  add_subdirectory(ortools/math_opt/io/python)
  add_subdirectory(ortools/math_opt/python)
endif()

#######################
## Python Packaging  ##
#######################
#file(MAKE_DIRECTORY python/${PYTHON_PROJECT})
configure_file(
  ${PROJECT_SOURCE_DIR}/ortools/python/__init__.py.in
  ${PROJECT_BINARY_DIR}/python/__init__.py.in
  @ONLY)
file(GENERATE
  OUTPUT ${PYTHON_PROJECT_DIR}/__init__.py
  INPUT ${PROJECT_BINARY_DIR}/python/__init__.py.in)

# Register proto and legacy subdirectory package directories for `__init__.py`.
foreach(_proto_file IN LISTS ORTOOLS_PYTHON_PROTOS)
  get_filename_component(_proto_dir "${_proto_file}" DIRECTORY)
  _ortools_register_python_dir("${_proto_dir}")
endforeach()
if(TARGET status_py_extension_stub)
  _ortools_register_python_dir("pybind11_abseil")
endif()
foreach(_subproject IN ITEMS
    init
    algorithms
    graph
    linear_solver
    ${PDLP_DIR}
    constraint_solver
    routing
    sat
    scheduling
    set_cover
    util)
  _ortools_register_python_dir("${PYTHON_PROJECT}/${_subproject}/python")
endforeach()
if(BUILD_MATH_OPT)
  _ortools_register_python_dir("${PYTHON_PROJECT}/math_opt/core/python")
  _ortools_register_python_dir("${PYTHON_PROJECT}/math_opt/elemental/python")
  _ortools_register_python_dir("${PYTHON_PROJECT}/math_opt/io/python")
  _ortools_register_python_dir("${PYTHON_PROJECT}/math_opt/python")
endif()

ortools_python_copy(
  DESTINATION linear_solver/python
  FILES
    ortools/linear_solver/python/model_builder.py
    ortools/linear_solver/python/model_builder_numbers.py)
if(BUILD_MATH_OPT)
  configure_file(
    ortools/math_opt/elemental/python/enums.py.in
    ${PYTHON_PROJECT_DIR}/math_opt/elemental/python/enums.py
    COPYONLY)
  set_property(GLOBAL APPEND PROPERTY ORTOOLS_PYTHON_STAGED_FILES
    "${PYTHON_PROJECT_DIR}/math_opt/elemental/python/enums.py")
  ortools_python_copy(
    DESTINATION math_opt/python
    FILES
      ortools/math_opt/python/bounded_expressions.py
      ortools/math_opt/python/callback.py
      ortools/math_opt/python/compute_infeasible_subsystem_result.py
      ortools/math_opt/python/errors.py
      ortools/math_opt/python/expressions.py
      ortools/math_opt/python/from_model.py
      ortools/math_opt/python/indicator_constraints.py
      ortools/math_opt/python/init_arguments.py
      ortools/math_opt/python/linear_constraints.py
      ortools/math_opt/python/mathopt.py
      ortools/math_opt/python/message_callback.py
      ortools/math_opt/python/model.py
      ortools/math_opt/python/model_parameters.py
      ortools/math_opt/python/normalized_inequality.py
      ortools/math_opt/python/normalize.py
      ortools/math_opt/python/objectives.py
      ortools/math_opt/python/parameters.py
      ortools/math_opt/python/quadratic_constraints.py
      ortools/math_opt/python/result.py
      ortools/math_opt/python/solution.py
      ortools/math_opt/python/solve.py
      ortools/math_opt/python/solver_resources.py
      ortools/math_opt/python/sparse_containers.py
      ortools/math_opt/python/statistics.py
      ortools/math_opt/python/variables.py)
  ortools_python_copy(
    DESTINATION math_opt/python/elemental
    FILES
      ortools/math_opt/python/elemental/elemental.py)
  ortools_python_copy(
    DESTINATION math_opt/python/ipc
    FILES
      ortools/math_opt/python/ipc/proto_converter.py
      ortools/math_opt/python/ipc/remote_http_solve.py)
  ortools_python_copy(
    DESTINATION math_opt/python/testing
    FILES
      ortools/math_opt/python/testing/compare_proto.py
      ortools/math_opt/python/testing/proto_matcher.py)
endif()
ortools_python_copy(
  DESTINATION sat/python
  FILES
    ortools/sat/python/cp_model.py)
ortools_python_copy(
  DESTINATION sat/colab
  FILES
    ortools/sat/colab/visualization.py)
ortools_python_copy(
  DESTINATION util/python
  FILES
    ortools/util/python/solve_interrupter.py
    ortools/util/python/status_streaming.py)

get_property(_init_dirs GLOBAL PROPERTY ORTOOLS_PYTHON_INIT_DIRS)
list(SORT _init_dirs)
foreach(_dir IN LISTS _init_dirs)
  if(NOT _dir STREQUAL "${PYTHON_PROJECT}")
    file(GENERATE OUTPUT "${PROJECT_BINARY_DIR}/python/${_dir}/__init__.py" CONTENT "")
  endif()
endforeach()

# Adds py.typed to make typed packages.
file(TOUCH ${PYTHON_PROJECT_DIR}/linear_solver/python/py.typed)
file(TOUCH ${PYTHON_PROJECT_DIR}/sat/py.typed)
file(TOUCH ${PYTHON_PROJECT_DIR}/sat/python/py.typed)

configure_file(
  ${PROJECT_SOURCE_DIR}/ortools/python/setup.py.in
  ${PROJECT_BINARY_DIR}/python/setup.py
  @ONLY)

#add_custom_command(
#  OUTPUT python/setup.py
#  DEPENDS ${PROJECT_BINARY_DIR}/python/setup.py
#  COMMAND ${CMAKE_COMMAND} -E copy setup.py setup.py
#  WORKING_DIRECTORY python)

configure_file(
  ${PROJECT_SOURCE_DIR}/ortools/python/README.pypi.txt
  ${PROJECT_BINARY_DIR}/python/README.txt
  COPYONLY)

configure_file(
  ${PROJECT_SOURCE_DIR}/LICENSE
  ${PROJECT_BINARY_DIR}/python/LICENSE
  COPYONLY)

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

set(_pybind11_abseil_libs)
if(TARGET status_py_extension_stub)
  list(APPEND _pybind11_abseil_libs status_py_extension_stub)
endif()

# TODO(b/581295568): Remove the hardcoded legacy list once `add_subdirectory()`
# is replaced by `include(generated/python)` (which registers extensions via
# `ortools_python_extension()`). Until then `ORTOOLS_PYTHON_EXTENSIONS` is empty.
set(_ortools_pybind11_libs)
foreach(_py_ext IN ITEMS
    init_pybind11
    knapsack_solver_pybind11
    linear_sum_assignment_pybind11
    max_flow_pybind11
    min_cost_flow_pybind11
    dag_shortest_path_pybind11
    constraint_solver_pybind11
    routing_pybind11
    pywraplp_pybind11
    model_builder_helper_pybind11
    math_opt_core_pybind11
    math_opt_elemental_pybind11
    math_opt_io_pybind11
    pdlp_pybind11
    cp_model_helper_pybind11
    rcpsp_pybind11
    set_cover_pybind11
    piecewise_linear_function_pybind11
    sorted_interval_list_pybind11
    solve_interrupter_pybind11
    solve_interrupter_testing_pybind11)
  if(TARGET ${_py_ext})
    list(APPEND _ortools_pybind11_libs ${_py_ext})
  endif()
endforeach()
get_property(_registered_exts GLOBAL PROPERTY ORTOOLS_PYTHON_EXTENSIONS)
foreach(_entry IN LISTS _registered_exts)
  string(REPLACE "|" ";" _parts "${_entry}")
  list(GET _parts 0 _ext_target)
  list(APPEND _ortools_pybind11_libs ${_ext_target})
endforeach()

set(_absl_shared_libs)
set(_absl_copy_cmd)
if(BUILD_absl)
  if(WIN32)
    if(TARGET absl::abseil_dll)
      set(_absl_shared_libs absl::abseil_dll)
      set(_absl_copy_cmd
        COMMAND ${CMAKE_COMMAND} -E copy
          $<TARGET_FILE:absl::abseil_dll>
          ${PYTHON_PROJECT}/.libs)
    endif()
  else()
    # These targets are BFS roots (not copied into `_absl_shared_libs`): walk
    # their transitive link deps (including `INTERFACE_LINK_LIBRARIES` on the
    # `ortools` umbrella) so every `libabsl_*.so` loaded from
    # `${PYTHON_PROJECT}/.libs` by OR-Tools and Python extensions is bundled.
    _ortools_collect_absl_shared_libs(_absl_shared_libs
      ${PROJECT_NAMESPACE}::ortools
      ${_pybind11_abseil_libs}
      ${_ortools_pybind11_libs})
    if(_absl_shared_libs)
      set(_absl_soname_files)
      foreach(_t IN LISTS _absl_shared_libs)
        list(APPEND _absl_soname_files "$<TARGET_SONAME_FILE:${_t}>")
      endforeach()
      set(_absl_copy_cmd
        COMMAND ${CMAKE_COMMAND} -E copy
          ${_absl_soname_files}
          ${PYTHON_PROJECT}/.libs)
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
      ${PYTHON_PROJECT}/.libs)
endif()

get_property(_python_staged_files GLOBAL PROPERTY ORTOOLS_PYTHON_STAGED_FILES)

add_custom_command(
  OUTPUT python/ortools_timestamp
  COMMAND ${CMAKE_COMMAND} -E remove -f ortools_timestamp
  COMMAND ${CMAKE_COMMAND} -E make_directory ${PYTHON_PROJECT}/.libs

  COMMAND ${CMAKE_COMMAND} -E
    $<IF:$<BOOL:${BUILD_ZLIB}>,copy,true>
    $<${need_unix_zlib_lib}:$<TARGET_SONAME_FILE:ZLIB::ZLIB>>
    $<${need_windows_zlib_lib}:$<TARGET_FILE:ZLIB::ZLIB>>
    ${PYTHON_PROJECT}/.libs

  COMMAND ${CMAKE_COMMAND} -E
    $<IF:$<BOOL:${BUILD_BZip2}>,copy,true>
    $<${need_unix_bzip2_lib}:$<TARGET_SONAME_FILE:BZip2::BZip2>>
    $<${need_windows_bzip2_lib}:$<TARGET_FILE:BZip2::BZip2>>
    ${PYTHON_PROJECT}/.libs

  ${_absl_copy_cmd}

  COMMAND ${CMAKE_COMMAND} -E
    $<IF:$<BOOL:${BUILD_re2}>,copy,true>
    $<${need_unix_re2_lib}:$<TARGET_SONAME_FILE:re2::re2>>
    $<${need_windows_re2_lib}:$<TARGET_FILE:re2::re2>>
    ${PYTHON_PROJECT}/.libs

  COMMAND ${CMAKE_COMMAND} -E
    $<IF:$<BOOL:${BUILD_Protobuf}>,copy,true>
    $<${need_unix_protobuf_lib}:$<TARGET_SONAME_FILE:protobuf::libprotobuf>>
    $<${need_unix_protobuf_lib}:$<TARGET_SONAME_FILE:utf8_validity>>
    $<${need_windows_protobuf_lib}:$<TARGET_FILE:protobuf::libprotobuf>>
    $<${need_windows_protobuf_lib}:$<TARGET_FILE:utf8_validity>>
    ${PYTHON_PROJECT}/.libs

  COMMAND ${CMAKE_COMMAND} -E
    $<IF:${need_unix_coinutils_lib},copy,true>
    $<${need_unix_coinutils_lib}:$<TARGET_SONAME_FILE:Coin::CoinUtils>>
    ${PYTHON_PROJECT}/.libs
  COMMAND ${CMAKE_COMMAND} -E
    $<IF:${need_unix_osi_lib},copy,true>
    $<${need_unix_osi_lib}:$<TARGET_SONAME_FILE:Coin::Osi>>
    ${PYTHON_PROJECT}/.libs
  COMMAND ${CMAKE_COMMAND} -E
    $<IF:${need_unix_clp_lib},copy,true>
    $<${need_unix_clp_lib}:$<TARGET_SONAME_FILE:Coin::Clp>>
    $<${need_unix_clp_lib}:$<TARGET_SONAME_FILE:Coin::OsiClp>>
    $<${need_unix_clp_lib}:$<TARGET_SONAME_FILE:Coin::ClpSolver>>
    ${PYTHON_PROJECT}/.libs
  COMMAND ${CMAKE_COMMAND} -E
    $<IF:${need_unix_cgl_lib},copy,true>
    $<${need_unix_cgl_lib}:$<TARGET_SONAME_FILE:Coin::Cgl>>
    ${PYTHON_PROJECT}/.libs
  COMMAND ${CMAKE_COMMAND} -E
    $<IF:${need_unix_cbc_lib},copy,true>
    $<${need_unix_cbc_lib}:$<TARGET_SONAME_FILE:Coin::Cbc>>
    $<${need_unix_cbc_lib}:$<TARGET_SONAME_FILE:Coin::OsiCbc>>
    $<${need_unix_cbc_lib}:$<TARGET_SONAME_FILE:Coin::CbcSolver>>
    ${PYTHON_PROJECT}/.libs

  COMMAND ${CMAKE_COMMAND} -E
    $<IF:$<BOOL:${BUILD_HIGHS}>,copy,true>
    $<${need_unix_highs_lib}:$<TARGET_SONAME_FILE:highs::highs>>
    $<${need_windows_highs_lib}:$<TARGET_FILE:highs::highs>>
    ${PYTHON_PROJECT}/.libs

  COMMAND ${CMAKE_COMMAND} -E
    $<IF:$<BOOL:${BUILD_SCIP}>,copy,true>
    $<${need_unix_scip_lib}:$<TARGET_SONAME_FILE:SCIP::libscip>>
    $<${need_windows_scip_lib}:$<TARGET_FILE:SCIP::libscip>>
    ${PYTHON_PROJECT}/.libs

  ${_ortools_copy_cmd}

  COMMAND ${CMAKE_COMMAND} -E touch ${PROJECT_BINARY_DIR}/python/ortools_timestamp
  MAIN_DEPENDENCY
    ortools/python/setup.py.in
  DEPENDS
    Py${PROJECT_NAME}_proto
    ${_absl_shared_libs}
    ${_ortools_shared_libs}
  WORKING_DIRECTORY python
  COMMAND_EXPAND_LISTS)

set(_pybind11_copy_cmds)
foreach(_entry IN LISTS _registered_exts)
  string(REPLACE "|" ";" _parts "${_entry}")
  list(GET _parts 0 _ext_target)
  list(GET _parts 1 _ext_dest)
  list(APPEND _pybind11_copy_cmds
    COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:${_ext_target}> ${_ext_dest})
endforeach()

# TODO(b/581295568): Remove the legacy hardcoded copy commands below once
# extensions switch to `ortools_python_extension()` (currently
# `_pybind11_copy_cmds` is empty, so nothing is copied twice).
add_custom_command(
  OUTPUT python/pybind11_timestamp
  COMMAND ${CMAKE_COMMAND} -E remove -f pybind11_timestamp
  COMMAND ${CMAKE_COMMAND} -E copy
   $<TARGET_FILE:init_pybind11> ${PYTHON_PROJECT}/init/python
  COMMAND ${CMAKE_COMMAND} -E copy
   $<TARGET_FILE:knapsack_solver_pybind11> ${PYTHON_PROJECT}/algorithms/python
  COMMAND ${CMAKE_COMMAND} -E copy
   $<TARGET_FILE:linear_sum_assignment_pybind11> ${PYTHON_PROJECT}/graph/python
  COMMAND ${CMAKE_COMMAND} -E copy
   $<TARGET_FILE:max_flow_pybind11> ${PYTHON_PROJECT}/graph/python
  COMMAND ${CMAKE_COMMAND} -E copy
   $<TARGET_FILE:min_cost_flow_pybind11> ${PYTHON_PROJECT}/graph/python
  COMMAND ${CMAKE_COMMAND} -E copy
   $<TARGET_FILE:dag_shortest_path_pybind11> ${PYTHON_PROJECT}/graph/python
  COMMAND ${CMAKE_COMMAND} -E copy
   $<TARGET_FILE:constraint_solver_pybind11> ${PYTHON_PROJECT}/constraint_solver/python
  COMMAND ${CMAKE_COMMAND} -E copy
   $<TARGET_FILE:pywraplp_pybind11> ${PYTHON_PROJECT}/linear_solver/python
  COMMAND ${CMAKE_COMMAND} -E copy
   $<TARGET_FILE:model_builder_helper_pybind11> ${PYTHON_PROJECT}/linear_solver/python
  COMMAND ${CMAKE_COMMAND} -E
   $<IF:$<BOOL:${BUILD_MATH_OPT}>,copy,true>
   $<TARGET_FILE:math_opt_core_pybind11> ${PYTHON_PROJECT}/math_opt/core/python
  COMMAND ${CMAKE_COMMAND} -E
   $<IF:$<BOOL:${BUILD_MATH_OPT}>,copy,true>
   $<TARGET_FILE:math_opt_elemental_pybind11> ${PYTHON_PROJECT}/math_opt/elemental/python
  COMMAND ${CMAKE_COMMAND} -E
   $<IF:$<BOOL:${BUILD_MATH_OPT}>,copy,true>
   $<TARGET_FILE:math_opt_io_pybind11> ${PYTHON_PROJECT}/math_opt/io/python
  COMMAND ${CMAKE_COMMAND} -E
   $<IF:$<BOOL:${BUILD_MATH_OPT}>,copy,true>
   $<TARGET_FILE:status_py_extension_stub> ${PYTHON_PROJECT}/../pybind11_abseil
  COMMAND ${CMAKE_COMMAND} -E
   $<IF:$<TARGET_EXISTS:pdlp_pybind11>,copy,true>
   $<$<TARGET_EXISTS:pdlp_pybind11>:$<TARGET_FILE:pdlp_pybind11>> ${PYTHON_PROJECT}/pdlp/python
  COMMAND ${CMAKE_COMMAND} -E copy
   $<TARGET_FILE:routing_pybind11> ${PYTHON_PROJECT}/routing/python
  COMMAND ${CMAKE_COMMAND} -E copy
   $<TARGET_FILE:cp_model_helper_pybind11> ${PYTHON_PROJECT}/sat/python
  COMMAND ${CMAKE_COMMAND} -E copy
   $<TARGET_FILE:rcpsp_pybind11> ${PYTHON_PROJECT}/scheduling/python
   COMMAND ${CMAKE_COMMAND} -E copy
   $<TARGET_FILE:set_cover_pybind11> ${PYTHON_PROJECT}/set_cover/python
  COMMAND ${CMAKE_COMMAND} -E copy
   $<TARGET_FILE:piecewise_linear_function_pybind11> ${PYTHON_PROJECT}/util/python
  COMMAND ${CMAKE_COMMAND} -E copy
   $<TARGET_FILE:sorted_interval_list_pybind11> ${PYTHON_PROJECT}/util/python
  COMMAND ${CMAKE_COMMAND} -E copy
   $<TARGET_FILE:solve_interrupter_pybind11> ${PYTHON_PROJECT}/util/python
  COMMAND ${CMAKE_COMMAND} -E
  $<IF:$<BOOL:${BUILD_PYTHON_TESTING}>,copy,true>
   $<$<TARGET_EXISTS:solve_interrupter_testing_pybind11>:$<TARGET_FILE:solve_interrupter_testing_pybind11>> ${PYTHON_PROJECT}/util/python
  ${_pybind11_copy_cmds}
  COMMAND ${CMAKE_COMMAND} -E touch ${PROJECT_BINARY_DIR}/python/pybind11_timestamp
  MAIN_DEPENDENCY
    ortools/python/setup.py.in
  DEPENDS
    ${_pybind11_abseil_libs}
    ${_ortools_pybind11_libs}
  WORKING_DIRECTORY python
  COMMAND_EXPAND_LISTS)


# Generate Stub
if(GENERATE_PYTHON_STUB)
# Look for required python modules
search_python_module(
  NAME mypy
  PACKAGE mypy
  NO_VERSION)

find_program(
  stubgen_EXECUTABLE
  NAMES stubgen stubgen.exe
  REQUIRED
)
message(STATUS "Python: stubgen: ${stubgen_EXECUTABLE}")

set(_stubgen_cmds)
get_property(_registered_stubs GLOBAL PROPERTY ORTOOLS_PYTHON_STUB_MODULES)
foreach(_mod IN LISTS _registered_stubs)
  list(APPEND _stubgen_cmds
    COMMAND ${stubgen_EXECUTABLE} -p ${_mod} --output .)
endforeach()

# TODO(b/581295568): Remove the legacy hardcoded OR-Tools `stubgen` commands
# below once extensions switch to `ortools_python_extension()` (currently
# `_stubgen_cmds` is empty, so nothing runs twice; keep `pybind11_abseil.*`).
add_custom_command(
  OUTPUT python/stub_timestamp
  COMMAND ${CMAKE_COMMAND} -E remove -f stub_timestamp
  COMMAND ${stubgen_EXECUTABLE} -p ortools.init.python.init --output .
  COMMAND ${stubgen_EXECUTABLE} -p ortools.algorithms.python.knapsack_solver --output .
  COMMAND ${stubgen_EXECUTABLE} -p ortools.graph.python.dag_shortest_path --output .
  COMMAND ${stubgen_EXECUTABLE} -p ortools.graph.python.linear_sum_assignment --output .
  COMMAND ${stubgen_EXECUTABLE} -p ortools.graph.python.max_flow --output .
  COMMAND ${stubgen_EXECUTABLE} -p ortools.graph.python.min_cost_flow --output .
  COMMAND ${stubgen_EXECUTABLE} -p ortools.constraint_solver.python.constraint_solver --output .
  COMMAND ${stubgen_EXECUTABLE} -p ortools.linear_solver.python.pywraplp --output .
  COMMAND ${stubgen_EXECUTABLE} -p ortools.linear_solver.python.model_builder_helper --output .
  COMMAND ${stubgen_EXECUTABLE} -p pybind11_abseil.status --output .
  COMMAND ${stubgen_EXECUTABLE} -p pybind11_abseil.absl_casters --output .
  COMMAND ${stubgen_EXECUTABLE} -p ortools.math_opt.core.python.solver --output .
  COMMAND ${stubgen_EXECUTABLE} -p ortools.pdlp.python.pdlp --output .
  COMMAND ${stubgen_EXECUTABLE} -p ortools.routing.python.routing --output .
  COMMAND ${stubgen_EXECUTABLE} -p ortools.sat.python.cp_model_helper --output .
  COMMAND ${stubgen_EXECUTABLE} -p ortools.scheduling.python.rcpsp --output .
  COMMAND ${stubgen_EXECUTABLE} -p ortools.set_cover.python.set_cover --output .
  COMMAND ${stubgen_EXECUTABLE} -p ortools.util.python.piecewise_linear_function --output .
  COMMAND ${stubgen_EXECUTABLE} -p ortools.util.python.sorted_interval_list --output .
  COMMAND ${stubgen_EXECUTABLE} -p ortools.util.python.pybind_solve_interrupter --output .
  ${_stubgen_cmds}
  COMMAND ${CMAKE_COMMAND} -E touch ${PROJECT_BINARY_DIR}/python/stub_timestamp
  MAIN_DEPENDENCY
    ortools/python/setup.py.in
  DEPENDS
    python/ortools_timestamp
    python/pybind11_timestamp
    ${_python_staged_files}
  WORKING_DIRECTORY python
  COMMAND_EXPAND_LISTS)
endif()

# Look for required python modules
search_python_module(
  NAME setuptools
  PACKAGE setuptools)
search_python_module(
  NAME wheel
  PACKAGE wheel)
search_python_module(
  NAME typing_extensions
  PACKAGE typing-extensions
  NO_VERSION)

add_custom_command(
  OUTPUT python/dist_timestamp
  COMMAND ${CMAKE_COMMAND} -E remove_directory dist
  #COMMAND ${Python3_EXECUTABLE} setup.py bdist_egg bdist_wheel
  COMMAND ${Python3_EXECUTABLE} setup.py bdist_wheel
  COMMAND ${CMAKE_COMMAND} -E touch ${PROJECT_BINARY_DIR}/python/dist_timestamp
  MAIN_DEPENDENCY
    ortools/python/setup.py.in
  DEPENDS
    python/setup.py
    python/ortools_timestamp
    python/pybind11_timestamp
    $<$<BOOL:${GENERATE_PYTHON_STUB}>:python/stub_timestamp>
    ${_python_staged_files}
  BYPRODUCTS
    python/${PYTHON_PROJECT}
    python/${PYTHON_PROJECT}.egg-info
    python/build
    python/dist
  WORKING_DIRECTORY python
  COMMAND_EXPAND_LISTS)

# Main Target
add_custom_target(python_package ALL
  DEPENDS
    python/dist_timestamp
  WORKING_DIRECTORY python)

# Install rules
configure_file(
  ${PROJECT_SOURCE_DIR}/cmake/python-install.cmake.in
  ${PROJECT_BINARY_DIR}/python/python-install.cmake
  @ONLY)
install(SCRIPT ${PROJECT_BINARY_DIR}/python/python-install.cmake)

if(BUILD_VENV)
  # make a virtualenv to install our python package in it
  add_custom_command(TARGET python_package POST_BUILD
    # Clean previous install otherwise pip install may do nothing
    COMMAND ${CMAKE_COMMAND} -E remove_directory ${VENV_DIR}
    COMMAND ${VENV_EXECUTABLE} -p ${Python3_EXECUTABLE}
    $<IF:$<BOOL:${VENV_USE_SYSTEM_SITE_PACKAGES}>,--system-site-packages,-q>
      ${VENV_DIR}
    #COMMAND ${VENV_EXECUTABLE} ${VENV_DIR}
    # Must NOT call it in a folder containing the setup.py otherwise pip call it
    # (i.e. "python setup.py bdist") while we want to consume the wheel package
    COMMAND ${VENV_Python3_EXECUTABLE} -m pip install
      --find-links=${CMAKE_CURRENT_BINARY_DIR}/python/dist ${PYTHON_PROJECT}==${PROJECT_VERSION}${PYTHON_RELEASE}
    # install modules only required to run examples
    COMMAND ${VENV_Python3_EXECUTABLE} -m pip install
      pandas matplotlib pytest scipy svgwrite
    BYPRODUCTS ${VENV_DIR}
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
    COMMENT "Create venv and install ${PYTHON_PROJECT}"
    VERBATIM)
endif()

if(BUILD_PYTHON_TESTING)
  configure_file(
    ${PROJECT_SOURCE_DIR}/ortools/init/python/version_test.py.in
    ${PROJECT_BINARY_DIR}/python/version_test.py
    @ONLY)

  # run the tests within the virtualenv
  add_test(NAME python_init_version_test
    COMMAND ${VENV_Python3_EXECUTABLE} ${PROJECT_BINARY_DIR}/python/version_test.py)
endif()

###############
## Doc rules ##
###############
if(BUILD_PYTHON_DOC)
  # add a target to generate API documentation with Doxygen
  find_package(Doxygen)
  if(DOXYGEN_FOUND)
    configure_file(${PROJECT_SOURCE_DIR}/ortools/python/Doxyfile.in ${PROJECT_BINARY_DIR}/python/Doxyfile @ONLY)
    file(DOWNLOAD
      https://raw.githubusercontent.com/jothepro/doxygen-awesome-css/v2.3.4/doxygen-awesome.css
      ${PROJECT_BINARY_DIR}/python/doxygen-awesome.css
      SHOW_PROGRESS
    )
    add_custom_target(${PROJECT_NAME}_python_doc ALL
      #COMMAND ${CMAKE_COMMAND} -E rm -rf ${PROJECT_BINARY_DIR}/docs/python
      COMMAND ${CMAKE_COMMAND} -E make_directory ${PROJECT_BINARY_DIR}/docs/python
      COMMAND ${DOXYGEN_EXECUTABLE} ${PROJECT_BINARY_DIR}/python/Doxyfile
      DEPENDS
        python_package
        ${PROJECT_BINARY_DIR}/python/Doxyfile
        ${PROJECT_BINARY_DIR}/python/doxygen-awesome.css
        ${PROJECT_SOURCE_DIR}/ortools/doxygen/header.html
        ${PROJECT_SOURCE_DIR}/ortools/doxygen/DoxygenLayout.xml
        ${PROJECT_SOURCE_DIR}/ortools/python/stylesheet.css
      WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}
      COMMENT "Generating Python API documentation with Doxygen"
      VERBATIM)
  else()
    message(WARNING "cmd `doxygen` not found, Python doc generation is disable!")
  endif()

  # pdoc doc
  find_program(PDOC_PRG NAMES pdoc)
  if (PDOC_PRG)
    # add a target to generate API documentation with pdoc
    add_custom_target(${PROJECT_NAME}_pdoc_doc ALL
      #COMMAND ${CMAKE_COMMAND} -E rm -rf ${PROJECT_BINARY_DIR}/docs/pdoc
      COMMAND ${CMAKE_COMMAND} -E make_directory ${PROJECT_BINARY_DIR}/docs/pdoc
      COMMAND ${PDOC_PRG}
      --logo https://developers.google.com/optimization/images/orLogo.png
      --no-search -d google
      --footer-text "OR-Tools v${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}"
      -o ${PROJECT_BINARY_DIR}/docs/pdoc
      ${PROJECT_BINARY_DIR}/python/ortools
      DEPENDS python_package
      WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}
      COMMENT "Generating Python API documentation with pdoc"
      VERBATIM)
  else()
    message(WARNING "cmd `pdoc` not found, Python doc generation is disable!")
  endif()
endif()

######################
##  Python Example  ##
######################
# add_python_example()
# CMake function to generate and build python example.
# Parameters:
#  FILE_NAME: the Python filename
#  COMPONENT_NAME: name of the ortools/ subdir where the test is located
#  note: automatically determined if located in ortools/<component>/samples/
# e.g.:
# add_python_example(
#   FILE_NAME
#     ${PROJECT_SOURCE_DIR}/examples/foo/bar.py
#   COMPONENT_NAME
#     foo
# )
function(add_python_example)
  set(options "")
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
    # example is located in example/<component_name>/
    get_filename_component(EXAMPLE_DIR ${EXAMPLE_FILE_NAME} DIRECTORY)
    get_filename_component(COMPONENT_NAME ${EXAMPLE_DIR} NAME)
  else()
    set(COMPONENT_NAME ${EXAMPLE_COMPONENT_NAME})
  endif()

  if(BUILD_PYTHON_TESTING)
    add_test(
      NAME python_${COMPONENT_NAME}_${EXAMPLE_NAME}
      COMMAND ${VENV_Python3_EXECUTABLE} ${EXAMPLE_FILE_NAME}
      WORKING_DIRECTORY ${VENV_DIR})
  endif()
  message(STATUS "Configuring example ${EXAMPLE_FILE_NAME} ...DONE")
endfunction()

# add_python_binary()
# CMake function to generate a shell wrapper to execute a Python program.
# Parameters:
#  NAME: the target name
#  FILE: the Python filename
# e.g.:
# add_python_binary(
#   NAME
#     foo_bin
#   FILE
#     ${PROJECT_SOURCE_DIR}/examples/foo/bar.py
# )
function(add_python_binary)
  set(options "")
  set(oneValueArgs NAME;FILE)
  set(multiValueArgs "")
  cmake_parse_arguments(PY_BINARY
    "${options}"
    "${oneValueArgs}"
    "${multiValueArgs}"
    ${ARGN}
  )
  message(STATUS "Configuring python binary ${PY_BINARY_NAME} ...")
  if(NOT PY_BINARY_NAME)
    message(FATAL_ERROR "no NAME provided for python binary")
  endif()
  if(NOT PY_BINARY_FILE)
    message(FATAL_ERROR "no FILE provided for python binary")
  endif()
  file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/${PY_BINARY_NAME}" "#!/usr/bin/env sh\n${VENV_Python3_EXECUTABLE} ${PY_BINARY_FILE} \"$@\"\n")
  file(CHMOD "${CMAKE_CURRENT_BINARY_DIR}/${PY_BINARY_NAME}"
      FILE_PERMISSIONS
          OWNER_READ OWNER_EXECUTE
          GROUP_READ GROUP_EXECUTE
          WORLD_READ WORLD_EXECUTE
  )
  add_executable("${PY_BINARY_NAME}" IMPORTED)
  set_target_properties("${PY_BINARY_NAME}" PROPERTIES IMPORTED_LOCATION "${CMAKE_CURRENT_BINARY_DIR}/${PY_BINARY_NAME}")
  message(STATUS "Configuring python binary ${PY_BINARY_NAME} ...DONE")
endfunction()
