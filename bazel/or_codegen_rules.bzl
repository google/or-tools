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

Keep these macros in sync with `ortools_codegen_py_library` and
`ortools_pybind_proto_library` in `cmake/python.cmake`.
"""

load("@rules_python//python:py_library.bzl", "py_library")
load("//bazel:or_pybind_rules.bzl", pybind_library = "or_pybind_library")

_GEN_PROTO_PYBIND11 = "//ortools/util/python:gen_proto_pybind11"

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
