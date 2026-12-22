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

"""Paired Bazel codegen macros for OR-Tools.

Keep Python macros in sync with `ortools_codegen_py_library` and
`ortools_pybind_proto_library` in `cmake/python.cmake`, and keep
`or_java_swig_proto_library` in sync with `ortools_java_swig_proto_library` in
`cmake/java.cmake`.
"""

load("@rules_python//python:py_library.bzl", "py_library")

load("//bazel:or_java_wrap_cc.bzl", "or_java_wrap_cc")
load("//bazel:or_pybind_rules.bzl", pybind_library = "or_pybind_library")

_GEN_PROTO_JAVA_SWIG = "//ortools/util/java:gen_proto_java_swig"

_GEN_PROTO_PYBIND11 = "//ortools/util/python:gen_proto_pybind11"

_GOOGLE_SWIG = "//ortools/base:base_swig"

def _stdout_gen_cmd(tool, args):
    if args:
        return "$(execpath {tool}) {args} > $@".format(tool = tool, args = " ".join(args))
    return "$(execpath {tool}) > $@".format(tool = tool)

def or_codegen_py_library(name, out, tool, args = [], deps = [], visibility = None, testonly = False, tags = [], **kwargs):
    """Generates a single Python module by redirecting a tool's stdout to `out`.

    Args:
      name: Name of the generated `py_library` target.
      out: Package-local output Python filename.
      tool: Executable label invoked to produce the module on stdout.
      args: Optional plain command-line arguments passed to `tool`.
      deps: Dependencies forwarded to the `py_library` target.
      visibility: Visibility of the `py_library` target.
      testonly: Whether the target and its helper `genrule` are test-only.
      tags: Tags attached to the target and its helper `genrule`.
      **kwargs: Additional keyword arguments forwarded to `py_library`.
    """
    gen_name = name + "_gen"
    native.genrule(
        name = gen_name,
        outs = [out],
        cmd = _stdout_gen_cmd(tool, args),
        tools = [tool],
        testonly = testonly,
        tags = tags,
        visibility = ["//visibility:private"],
    )
    py_library(
        name = name,
        srcs = [":" + gen_name],
        deps = deps,
        testonly = testonly,
        tags = tags,
        visibility = visibility,
        **kwargs
    )

def or_pybind_proto_library(name, proto, wrapper_name, namespace_name, roots, deps = [], visibility = None, testonly = False, tags = []):
    """Generates pybind11 wrapper bindings for a `proto_library` via `gen_proto_pybind11`.

    Args:
      name: Name of the `pybind_library` target and output `<name>.{h,cc}` stem.
      proto: Single-file `proto_library` label providing the descriptor set.
      wrapper_name: Value passed to `--name` (`DefinePybindWrapperFor<name>`).
      namespace_name: C++ namespace passed to `--namespace_name`.
      roots: Root proto message names passed comma-joined to `--roots`.
      deps: Additional dependencies forwarded to the `pybind_library` target.
      visibility: Visibility of the `pybind_library` target.
      testonly: Whether the target and its helper rules are test-only.
      tags: Tags attached to the target and its helper rules.
    """
    desc_name = name + "_descriptor_set"
    gen_name = name + "_gen"
    hdr = name + ".h"
    src = name + ".cc"

    # Wrap the proto_library in a filegroup so genrule receives its DefaultInfo
    # output (the direct descriptor set) instead of its transitive .proto sources.
    native.filegroup(
        name = desc_name,
        srcs = [proto],
        testonly = testonly,
        tags = tags,
        visibility = ["//visibility:private"],
    )
    native.genrule(
        name = gen_name,
        srcs = [":" + desc_name],
        outs = [hdr, src],
        cmd = (
            "$(execpath {tool})" +
            " --name={wrapper_name}" +
            " --namespace_name={namespace_name}" +
            " --roots={roots}" +
            " --descriptor_set=$<" +
            " --output_filebase=$(@D)/{name}"
        ).format(
            tool = _GEN_PROTO_PYBIND11,
            wrapper_name = wrapper_name,
            namespace_name = namespace_name,
            roots = ",".join(roots),
            name = name,
        ),
        tools = [_GEN_PROTO_PYBIND11],
        testonly = testonly,
        tags = tags,
        visibility = ["//visibility:private"],
    )
    pybind_library(
        name = name,
        srcs = [src],
        hdrs = [hdr],
        deps = [":" + gen_name] + deps,
        testonly = testonly,
        tags = tags,
        visibility = visibility,
    )

def or_java_swig_proto_library(
        name,
        proto,
        package,
        roots,
        enums = [],
        directors = False,
        public_javabody = False,
        deps = [],
        java_deps = [],
        visibility = None,
        testonly = False,
        tags = [],
        **kwargs):
    """Generates Java SWIG wrapper bindings for a `proto_library` via `gen_proto_java_swig`.

    Args:
      name: Name of the `or_java_wrap_cc` target, SWIG module, and output `<name>.swig` stem.
      proto: Single-file `proto_library` label providing the descriptor set.
      package: Java package for the generated SWIG classes.
      roots: Root proto message names passed comma-joined to `--roots`.
      enums: Optional top-level enum names passed comma-joined to `--enums`.
      directors: Whether to enable SWIG directors (`--directors` and OSS `use_directors`).
      public_javabody: Whether to pass `--public_javabody`.
      deps: C++ dependencies forwarded to `or_java_wrap_cc`.
      java_deps: Java dependencies forwarded to `or_java_wrap_cc`.
      visibility: Visibility of the `or_java_wrap_cc` target.
      testonly: Whether the target and its helper rules are test-only.
      tags: Tags attached to the target and its helper rules.
      **kwargs: Additional keyword arguments forwarded to `or_java_wrap_cc`.
    """
    desc_name = name + "_descriptor_set"
    gen_name = name + "_gen"
    swig_out = name + ".swig"

    # Wrap the proto_library in a filegroup so genrule receives its DefaultInfo
    # output (the direct descriptor set) instead of its transitive .proto sources.
    native.filegroup(
        name = desc_name,
        srcs = [proto],
        testonly = testonly,
        tags = tags,
        visibility = ["//visibility:private"],
    )

    cmd_parts = [
        "$(execpath {tool})".format(tool = _GEN_PROTO_JAVA_SWIG),
        "--module_name={name}".format(name = name),
    ]
    if directors:
        cmd_parts.append("--directors")
    if public_javabody:
        cmd_parts.append("--public_javabody")
    cmd_parts.append("--roots={roots}".format(roots = ",".join(roots)))
    if enums:
        cmd_parts.append("--enums={enums}".format(enums = ",".join(enums)))
    cmd_parts.extend([
        "--descriptor_set=$<",
        "--output_file=$@",
    ])

    native.genrule(
        name = gen_name,
        srcs = [":" + desc_name],
        outs = [swig_out],
        cmd = " ".join(cmd_parts),
        tools = [_GEN_PROTO_JAVA_SWIG],
        testonly = testonly,
        tags = tags,
        visibility = ["//visibility:private"],
    )

    wrap_kwargs = dict(kwargs)

    wrap_kwargs["use_directors"] = directors

    or_java_wrap_cc(
        name = name,
        srcs = [swig_out],
        package = package,
        deps = deps,
        java_deps = java_deps,
        swig_includes = [_GOOGLE_SWIG],
        visibility = visibility,
        testonly = testonly,
        tags = tags,
        **wrap_kwargs
    )
