module ORToolsBinaries

export libortools_core, libortools_math_opt

const _SRC_DIR = @__DIR__
const _DEPS_DIR = joinpath(_SRC_DIR, "..", "deps")
const _LIB_DIR = joinpath(_DEPS_DIR, "lib")

if Sys.islinux()
    const libortools_core = joinpath(_LIB_DIR, "libortools_core.so")
    const libortools_math_opt = joinpath(_LIB_DIR, "libortools_math_opt.so")
elseif Sys.isapple()
    const libortools_core = joinpath(_LIB_DIR, "libortools_core.dylib")
    const libortools_math_opt = joinpath(_LIB_DIR, "libortools_math_opt.dylib")
elseif Sys.iswindows()
    const libortools_core = joinpath(_LIB_DIR, "ortools_core.dll")
    const libortools_math_opt = joinpath(_LIB_DIR, "ortools_math_opt.dll")
else
    @error "Platform not supported! If ORTools_jll provides binaries for your platform, prefer using them rather than this package."
end

for lib in (libortools_core, libortools_math_opt)
    if !isfile(lib)
        @error "Installing ORToolsBinaries failed, the expected binary is not available at the expected path ($lib)"
    end
end

end
