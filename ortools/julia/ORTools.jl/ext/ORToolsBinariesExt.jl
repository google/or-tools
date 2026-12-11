module ORToolsBinariesExt

using ORTools
using ORToolsBinaries

function __init__()
  ORTools.set_library(
    ORToolsBinaries.libortools_core,
    ORToolsBinaries.libortools_math_opt,
  )
  @info "ORTools.jl loaded ORToolsBinaries: $(ORToolsBinaries.libortools_core), $(ORToolsBinaries.libortools_math_opt)"
end

end
