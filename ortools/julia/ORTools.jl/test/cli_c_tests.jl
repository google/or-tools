#!/usr/bin/env julia

# Checks whether the given dynamic library has the required symbols for
# ORTools.jl.
#
# This script is super light so that it can be run easily from automated tests
# when building OR-Tools.

using Libdl

function main(ARGS)
    if length(ARGS) != 1 && length(ARGS) != 2
        error(
            "Expected usage: ./$(PROGRAM_FILE) /path/to/libortools_core.so " *
            "[/path/to/libortools_math_opt.so]",
        )
    end

    core_path = ARGS[1]
    math_opt_path = length(ARGS) == 2 ? ARGS[2] : ARGS[1]

    println("Testing core shared library $(core_path)...")
    core_lib = Libdl.dlopen(core_path)
    if core_lib === nothing
        # This should never happen, as dlopen is supposed to error if it fails.
        return -1
    end
    println("Successfully loaded the shared library $(core_path)!")

    cp_sat_fct = Libdl.dlsym(core_lib, :SolveCpModelWithParameters)
    if cp_sat_fct === nothing
        # This should never happen, as dlsym is supposed to error if it fails.
        return -1
    end
    println(
        "Successfully loaded the function SolveCpModelWithParameters from " *
        "the shared library $(core_path)!",
    )

    println("Testing math_opt shared library $(math_opt_path)...")
    math_opt_lib = math_opt_path == core_path ? core_lib : Libdl.dlopen(math_opt_path)
    if math_opt_lib === nothing
        # This should never happen, as dlopen is supposed to error if it fails.
        return -1
    end
    println("Successfully loaded the shared library $(math_opt_path)!")

    math_opt_fct = Libdl.dlsym(math_opt_lib, :MathOptSolve)
    if math_opt_fct === nothing
        # This should never happen, as dlsym is supposed to error if it fails.
        return -1
    end
    println(
        "Successfully loaded the function MathOptSolve from the shared " *
        "library $(math_opt_path)!",
    )
    return 0
end

# With Julia 1.11+: @main
exit(main(ARGS))
