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

"""Rule to run a binary target as a Bazel test."""

def _run_binary_test_impl(ctx):
    binary = ctx.executable.binary
    is_windows = ctx.target_platform_has_constraint(
        ctx.attr._windows_constraint[platform_common.ConstraintValueInfo],
    )
    if is_windows:
        wrapper = ctx.actions.declare_file(ctx.label.name + ".bat")
        content = '@echo off\r\n"{}" %*\r\n'.format(
            binary.short_path.replace("/", "\\"),
        )
    else:
        wrapper = ctx.actions.declare_file(ctx.label.name + ".sh")
        content = '#!/usr/bin/env bash\nset -euo pipefail\nexec "./{}" "$@"\n'.format(
            binary.short_path,
        )
    ctx.actions.write(output = wrapper, content = content, is_executable = True)
    runfiles = ctx.runfiles(files = [binary] + ctx.files.data).merge_all(
        [ctx.attr.binary[DefaultInfo].default_runfiles] +
        [d[DefaultInfo].default_runfiles for d in ctx.attr.data],
    )
    return [DefaultInfo(executable = wrapper, runfiles = runfiles)]

run_binary_test = rule(
    implementation = _run_binary_test_impl,
    test = True,
    attrs = {
        "binary": attr.label(
            mandatory = True,
            executable = True,
            cfg = "target",
        ),
        "data": attr.label_list(allow_files = True, default = []),
        "_windows_constraint": attr.label(
            default = "@platforms//os:windows",
        ),
    },
)
