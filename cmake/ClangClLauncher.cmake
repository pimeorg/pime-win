# Invoked by CMake C_COMPILER_LAUNCHER:
#   cmake -DCLANG_CL=<path> [-DEXTRA_DEFS=...] -P ClangClLauncher.cmake -- <cl.exe> <args...>
set(args)
set(after_sep FALSE)
set(skipped_cl FALSE)
math(EXPR last_arg "${CMAKE_ARGC} - 1")
foreach(i RANGE 0 ${last_arg})
    set(a "${CMAKE_ARGV${i}}")
    if(NOT after_sep)
        if(a STREQUAL "--")
            set(after_sep TRUE)
        endif()
    elseif(NOT skipped_cl)
        set(skipped_cl TRUE)
    elseif(NOT a STREQUAL "/showIncludes" AND NOT a MATCHES "^/Fd" AND NOT a STREQUAL "/FS")
        list(APPEND args "${a}")
    endif()
endforeach()

separate_arguments(extra_list NATIVE_COMMAND "${EXTRA_DEFS}")
execute_process(
    COMMAND "${CLANG_CL}" ${args}
        ${extra_list}
        /clang:-O3
        /clang:-march=x86-64-v3
        /clang:-fomit-frame-pointer
        /clang:-fno-math-errno
        -Wno-everything
    RESULT_VARIABLE rc
)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "clang-cl failed with exit code ${rc}")
endif()
