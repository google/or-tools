module ORToolsJllExt

using ORTools
using ORTools_jll

function __init__()
  if isdefined(ORTools_jll, :libortools_core) &&
     isdefined(ORTools_jll, :libortools_math_opt)
    ORTools.set_library(
      ORTools_jll.libortools_core,
      ORTools_jll.libortools_math_opt,
    )
    @info "ORTools.jl loaded ORTools_jll: $(ORTools_jll.libortools_core), $(ORTools_jll.libortools_math_opt)"
  else
    ORTools.set_library(ORTools_jll.libortools)
    @info "ORTools.jl loaded ORTools_jll: $(ORTools_jll.libortools)"
  end
end

end
