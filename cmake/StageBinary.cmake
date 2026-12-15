# Copies a built binary into the dist directory.
#
#   cmake -DSOURCE=<file> -DDEST_DIR=<dir> -P cmake/StageBinary.cmake
#
# Windows refuses to overwrite a DLL/EXE that a process has loaded. Try to move
# the old copy to <name>.old first; if the rename or copy is denied, keep the
# existing file and warn instead of failing the whole build. The stale binary
# takes effect after the host that loaded it exits and the build is rerun.

if(NOT SOURCE OR NOT DEST_DIR)
    message(FATAL_ERROR "StageBinary: SOURCE and DEST_DIR are required")
endif()

get_filename_component(name "${SOURCE}" NAME)
set(dest "${DEST_DIR}/${name}")

# Clean up any unlocked .old* leftovers from earlier builds.
file(GLOB stale_olds "${dest}.old*")
foreach(old_file IN LISTS stale_olds)
    execute_process(COMMAND "${CMAKE_COMMAND}" -E rm -f "${old_file}"
                    OUTPUT_QUIET ERROR_QUIET)
endforeach()

if(EXISTS "${dest}")
    string(RANDOM LENGTH 6 ALPHABET "0123456789abcdef" tag)
    set(old_dest "${dest}.old.${tag}")
    execute_process(COMMAND "${CMAKE_COMMAND}" -E rename "${dest}" "${old_dest}"
                    RESULT_VARIABLE renamed
                    OUTPUT_QUIET ERROR_QUIET)
    if(NOT renamed EQUAL 0)
        message(STATUS "StageBinary: ${name} is loaded; staging a copy instead")
    endif()
endif()

execute_process(COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                        "${SOURCE}" "${dest}"
                RESULT_VARIABLE copied
                OUTPUT_QUIET ERROR_QUIET)
if(copied EQUAL 0)
    if(DEFINED old_dest)
        execute_process(COMMAND "${CMAKE_COMMAND}" -E rm -f "${old_dest}"
                        OUTPUT_QUIET ERROR_QUIET)
    endif()
else()
    if(DEFINED old_dest AND EXISTS "${old_dest}" AND NOT EXISTS "${dest}")
        execute_process(COMMAND "${CMAKE_COMMAND}" -E rename "${old_dest}"
                                "${dest}"
                        OUTPUT_QUIET ERROR_QUIET)
    endif()
    message(WARNING "StageBinary: could not replace ${name}; a host has it loaded. "
                    "Close that program and rebuild to update it.")
endif()
