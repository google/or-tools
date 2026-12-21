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

"""Wrapper rules around pybind_extension and pybind_library for OR-Tools.

Used in the open-source Bazel build to:

1. Inject default flags: prepend `ORTOOLS_DEFAULT_COPTS` to `copts` and
   `ORTOOLS_DEFAULT_LINKOPTS` to `linkopts` (before target-specific flags so
   individual targets can override them) without repeating them in every BUILD
   file.
2. Support `py_deps` on `or_pybind_extension`: several extensions load sibling
   extensions, `py_proto_library` modules, or Python packages (such as `numpy`)
   at runtime (e.g. via `pybind11::module::import(...)`) rather than linking
   against them. `@pybind11_bazel`'s `pybind_extension` has no `py_deps`
   attribute and emits only `<name>.so`, `<name>.pyd`, and a `native.alias` for
   `<name>`.

   `or_pybind_extension` exposes `<name>` as a `py_library` with the compiled
   extension in `data` and `py_deps` in `deps`. Because `cc_binary` never emits
   `PyInfo`, putting `py_deps` in `cc_binary.data` would only merge
   `DefaultInfo` runfiles, which is enough for main-repo sibling `.so` files
   (the repo root is already on `sys.path`) but omits `PyInfo` (`imports` and
   `transitive_sources`) needed by external packages (such as `numpy` or
   `@protobuf//:protobuf_python`) to place their import roots on `sys.path`.

   `or_pybind_extension` calls `cc_binary` directly instead of delegating to
   `@pybind11_bazel`'s `pybind_extension` because `pybind_extension(name)`
   already claims `<name>` via `native.alias`, while passing a different name
   (e.g. `<name>_ext`) would change the shared-library filename and break
   Python imports matching `PYBIND11_MODULE(<name>, m)` without an extra copy.
   Calling `cc_binary` directly preserves those filenames and visibility while
   reusing `PYBIND_COPTS`, `PYBIND_DEPS`, and `PYBIND_FEATURES`; keep
   `_EXT_COPTS` and `_EXT_LINKOPTS` in sync with `@pybind11_bazel` on upgrades.
"""

load("@rules_cc//cc:cc_binary.bzl", "cc_binary")
load("@rules_python//python:py_library.bzl", "py_library")
load("//ortools/copts:configure_copts.bzl", "ORTOOLS_DEFAULT_COPTS", "ORTOOLS_DEFAULT_LINKOPTS")
load("@pybind11_bazel//:build_defs.bzl", "PYBIND_COPTS", "PYBIND_DEPS", "PYBIND_FEATURES", "pybind_library")

_EXT_COPTS = select({
    "@rules_cc//cc/compiler:msvc-cl": [],
    "//conditions:default": ["-fvisibility=hidden"],
})

_EXT_LINKOPTS = select({
    "@platforms//os:macos": ["-undefined", "dynamic_lookup"],
    "@rules_cc//cc/compiler:msvc-cl": [],
    "//conditions:default": ["-Wl,-Bsymbolic"],
})

_NOT_WINDOWS = select({
    "@platforms//os:windows": ["@platforms//:incompatible"],
    "//conditions:default": [],
})

_ONLY_WINDOWS = select({
    "@platforms//os:windows": [],
    "//conditions:default": ["@platforms//:incompatible"],
})

def or_pybind_extension(
        name,
        copts = [],
        features = [],
        linkopts = [],
        tags = [],
        deps = [],
        py_deps = [],
        visibility = None,
        **kwargs):
    """Builds a pybind11 extension with OR-Tools defaults and `py_deps`.

    Mirrors `@pybind11_bazel`'s `pybind_extension` (`<name>.so` and
    `<name>.pyd`), except `<name>` is a `py_library` forwarding `py_deps`
    instead of a `native.alias` to the shared library.

    Args:
      name: Name of the extension module and public `py_library` target.
      copts: Additional compiler options appended after ORTOOLS_DEFAULT_COPTS.
      features: Additional C++ toolchain features.
      linkopts: Additional linker options appended after ORTOOLS_DEFAULT_LINKOPTS.
      tags: Tags applied to the extension and wrapper `py_library`.
      deps: C++ dependencies (`cc_library` or `pybind_library`).
      py_deps: Python runtime dependencies (`py_library`, `py_proto_library`,
        and other `or_pybind_extension` targets).
      visibility: Visibility applied to `<name>`, `<name>.so`, and `<name>.pyd`.
      **kwargs: Additional keyword arguments forwarded to `cc_binary`.
    """
    cc_tags = tags + ["req_dep=%s" % dep for dep in PYBIND_DEPS]
    for ext, compat in ((".so", _NOT_WINDOWS), (".pyd", _ONLY_WINDOWS)):
        cc_binary(
            name = name + ext,
            copts = ORTOOLS_DEFAULT_COPTS + copts + PYBIND_COPTS + _EXT_COPTS,
            features = features + PYBIND_FEATURES,
            linkopts = ORTOOLS_DEFAULT_LINKOPTS + linkopts + _EXT_LINKOPTS,
            linkshared = True,
            tags = cc_tags,
            target_compatible_with = compat,
            visibility = visibility,
            deps = deps + PYBIND_DEPS,
            **kwargs
        )

    py_library(
        name = name,
        data = select({
            "@platforms//os:windows": [":" + name + ".pyd"],
            "//conditions:default": [":" + name + ".so"],
        }),
        tags = tags,
        testonly = kwargs.get("testonly"),
        visibility = visibility,
        deps = py_deps,
    )

def or_pybind_library(name, copts = [], linkopts = [], **kwargs):
    """Wrapper around pybind_library that adds OR-Tools default copts and linkopts.

    Args:
      name: The name of the pybind_library target.
      copts: Additional compiler options to append after ORTOOLS_DEFAULT_COPTS.
      linkopts: Additional linker options to append after ORTOOLS_DEFAULT_LINKOPTS.
      **kwargs: Additional keyword arguments forwarded to pybind_library.
    """
    pybind_library(
        name = name,
        copts = ORTOOLS_DEFAULT_COPTS + copts,
        linkopts = ORTOOLS_DEFAULT_LINKOPTS + linkopts,
        **kwargs
    )
