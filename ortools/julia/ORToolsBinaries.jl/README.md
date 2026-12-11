# ORToolsBinaries

This package, upon installation, downloads the latest OR-Tools binaries from
GitHub. This is especially useful on platforms like Windows or ARM64/Aarch64
because no JLL is available for them.

This package otherwise provides the same interface as
[`ORTools_jll.jl`](https://github.com/JuliaBinaryWrappers/ORTools_jll.jl),
i.e. global variables `libortools_core` and `libortools_math_opt` containing
the paths to the local copies of the OR-Tools shared libraries.
