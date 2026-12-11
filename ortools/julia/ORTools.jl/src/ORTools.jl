module ORTools

import MathOptInterface as MOI

# Paths to the OR-Tools shared libraries.
# `ccall` accepts a global variable as the library name, but not an
# arbitrary expression such as `libortools_core[]`; Julia v1.13 enforces this.
global libortools_core::String = ""
global libortools_math_opt::String = ""

# Set the library paths to be used by the C wrappers. This function is mostly
# intended for use by the extension packages.
#
# If you want to use custom libraries, call this function with the paths to the
# libraries before using any other function in this package (technically, any
# function that uses the C APIs like `solve`).
function set_library(core_path::String, math_opt_path::String = core_path)
  global libortools_core = core_path
  global libortools_math_opt = math_opt_path
  return
end

function __init__()
  if Base.find_package("ORTools_jll") === nothing &&
     Base.find_package("ORToolsBinaries") === nothing
    # TODO(ochibobow): update when we support remote solves, it should still be
    # a warning, but the package will work (albeit only locally).
    @warn "Neither ORTools_jll nor ORToolsBinaries is installed. Install one " *
          "of them to use OR-Tools. ORTools.jl will not work without either. " *
          "Import one of these two packages."
    # For the reader: when the two are installed and imported, the one that gets
    # used is the last one.
  end
end

# Lower level C-dependency.
include("c_wrapper/utils.jl")
include("c_wrapper/cpsat.jl")
include("c_wrapper/math_opt.jl")
# MOI-level wrappers.
include("moi_wrapper/utils.jl")
include("moi_wrapper/Type_wrappers.jl")
include("moi_wrapper/MOI_wrapper.jl")

end
