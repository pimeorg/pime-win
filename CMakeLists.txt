cmake_minimum_required(VERSION 3.25)

project(pime_win VERSION 1.0.0 LANGUAGES C CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

if(NOT MSVC)
    message(FATAL_ERROR "pime-win targets MSVC (cl.exe). Use build.bat / vcvars64.")
endif()

# Under UTF-8 consoles (chcp 65001 / pwsh) on Chinese Windows, CMake can decode
# cl.exe's UTF-8 /showIncludes prefix as CP936 mojibake ("娉ㄦ剰: ..."), breaking
# Ninja header dependency tracking and leaving stale .obj ABI layouts.
if(CMAKE_GENERATOR MATCHES "Ninja" AND CMAKE_CL_SHOWINCLUDES_PREFIX MATCHES "娉ㄦ剰")
    set(CMAKE_C_CL_SHOWINCLUDES_PREFIX "注意: 包含文件:  ")
    set(CMAKE_CXX_CL_SHOWINCLUDES_PREFIX "注意: 包含文件:  ")
    set(CMAKE_CL_SHOWINCLUDES_PREFIX "注意: 包含文件:  ")
endif()

# ---------------------------------------------------------------------------
# Sources of the reused pieces: pime-core (native kernel), shared third_party
# (WAMR + Lua 5.4) and the released scheme packages from pime-public-plugin.
# ---------------------------------------------------------------------------
set(PIME_CORE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../pime-core" CACHE PATH
    "pime-core checkout")
set(PIME_THIRD_PARTY_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../third_party" CACHE PATH
    "shared third_party directory (wamr, lua-5.4.8)")
set(PIME_WAMR_DIR "${PIME_THIRD_PARTY_DIR}/wamr" CACHE PATH
    "WAMR source tree")
set(PIME_DIST_DIR "${CMAKE_BINARY_DIR}/dist" CACHE PATH "Staging directory")

if(NOT EXISTS "${PIME_CORE_DIR}/include/pime/hal.h")
    message(FATAL_ERROR "pime-core not found at ${PIME_CORE_DIR}")
endif()
if(NOT EXISTS "${PIME_WAMR_DIR}/core/iwasm/include/wasm_export.h")
    message(FATAL_ERROR "WAMR not found at ${PIME_WAMR_DIR}")
endif()

# WAMR is built in an isolated directory so its global include paths and
# compile definitions do not leak into the rest of the project.
add_subdirectory(cmake/wamr)

# Lua 5.4 for Lua plugins (pime-clipboard, the learn/service Lua plugins).
# The kernel's Lua host removes io/os/package/debug from the sandbox after
# luaL_openlibs, so the full standard library is linked here.
set(PIME_LUA_DIR "${PIME_THIRD_PARTY_DIR}/lua-5.4.8/src" CACHE PATH
    "Lua 5.4 source directory")
if(NOT EXISTS "${PIME_LUA_DIR}/lua.h")
    message(FATAL_ERROR "Lua 5.4 source not found at ${PIME_LUA_DIR}")
endif()
add_library(pime_lua STATIC
    "${PIME_LUA_DIR}/lapi.c" "${PIME_LUA_DIR}/lauxlib.c"
    "${PIME_LUA_DIR}/lbaselib.c" "${PIME_LUA_DIR}/lcode.c"
    "${PIME_LUA_DIR}/lcorolib.c" "${PIME_LUA_DIR}/lctype.c"
    "${PIME_LUA_DIR}/ldblib.c" "${PIME_LUA_DIR}/ldebug.c"
    "${PIME_LUA_DIR}/ldo.c" "${PIME_LUA_DIR}/ldump.c"
    "${PIME_LUA_DIR}/lfunc.c" "${PIME_LUA_DIR}/lgc.c"
    "${PIME_LUA_DIR}/linit.c" "${PIME_LUA_DIR}/liolib.c"
    "${PIME_LUA_DIR}/llex.c" "${PIME_LUA_DIR}/lmathlib.c"
    "${PIME_LUA_DIR}/lmem.c" "${PIME_LUA_DIR}/loadlib.c"
    "${PIME_LUA_DIR}/lobject.c" "${PIME_LUA_DIR}/lopcodes.c"
    "${PIME_LUA_DIR}/loslib.c" "${PIME_LUA_DIR}/lparser.c"
    "${PIME_LUA_DIR}/lstate.c" "${PIME_LUA_DIR}/lstring.c"
    "${PIME_LUA_DIR}/lstrlib.c" "${PIME_LUA_DIR}/ltable.c"
    "${PIME_LUA_DIR}/ltablib.c" "${PIME_LUA_DIR}/ltm.c"
    "${PIME_LUA_DIR}/lundump.c" "${PIME_LUA_DIR}/lutf8lib.c"
    "${PIME_LUA_DIR}/lvm.c" "${PIME_LUA_DIR}/lzio.c")
target_include_directories(pime_lua PUBLIC "${PIME_LUA_DIR}")
target_compile_definitions(pime_lua PRIVATE _CRT_SECURE_NO_WARNINGS)
set_target_properties(pime_lua PROPERTIES C_STANDARD 99)
find_program(PIME_CLANG_CL NAMES clang-cl
    PATHS
        "$ENV{ANDROID_NDK_HOME}/toolchains/llvm/prebuilt/windows-x86_64/bin"
        "E:/andiod/andriod-sdk/ndk/28.2.13676358/toolchains/llvm/prebuilt/windows-x86_64/bin"
        "$ENV{LLVMInstallDir}/bin"
        "$ENV{ProgramFiles}/LLVM/bin"
)
if(PIME_CLANG_CL)
    set_target_properties(pime_lua PROPERTIES
        C_COMPILER_LAUNCHER
        "${CMAKE_COMMAND};-DCLANG_CL=${PIME_CLANG_CL};-DEXTRA_DEFS=-DLUA_USE_JUMPTABLE=1;-P;${CMAKE_CURRENT_SOURCE_DIR}/cmake/ClangClLauncher.cmake;--"
    )
endif()

add_compile_options(
    "$<$<AND:$<CONFIG:Release>,$<OR:$<COMPILE_LANGUAGE:C>,$<COMPILE_LANGUAGE:CXX>>>:/Oi;/Ot;/Gy;/Gw;/arch:AVX2>"
)
add_link_options(
    "$<$<CONFIG:Release>:/OPT:REF;/OPT:ICF>"
)
# The kernel is linked statically: an in-proc TSF DLL is loaded into arbitrary
# applications, and DLL search order would not find pime_core.dll next to it.
set(PIME_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(PIME_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(PIME_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(PIME_SANITIZE_ADDRESS OFF CACHE BOOL "" FORCE)
set(PIME_SANITIZE_UNDEFINED OFF CACHE BOOL "" FORCE)
set(PIME_BUILD_WASM ON CACHE BOOL "" FORCE)
set(PIME_BUILD_LUA ON CACHE BOOL "" FORCE)
set(PIME_LUA_TARGET pime_lua CACHE STRING "" FORCE)
set(PIME_LUA_INCLUDE_DIR "${PIME_LUA_DIR}" CACHE PATH "" FORCE)
set(PIME_WAMR_INCLUDE_DIR "${PIME_WAMR_DIR}/core/iwasm/include" CACHE PATH "" FORCE)
set(PIME_WAMR_LIBRARY vmlib CACHE STRING "" FORCE)
# Core's install/export rules assume a shared kernel; the Windows host stages
# a self-contained directory instead of installing pime_core.
set(CMAKE_SKIP_INSTALL_RULES ON)
add_subdirectory("${PIME_CORE_DIR}" "${CMAKE_BINARY_DIR}/pime-core")

# ---------------------------------------------------------------------------
# Shared host layers
# ---------------------------------------------------------------------------
add_library(pime_host STATIC
    src/common/win_util.cpp
    src/common/log.cpp
    src/common/settings.cpp
    src/common/chain_file.cpp
    src/common/store_key.cpp
    src/common/user_dict_format.cpp
    src/common/pdict_compiler.cpp
    src/engine/core_engine.cpp
    src/tsf/ipc_client.cpp
)
target_include_directories(pime_host PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/../pime-core/include"
)
target_compile_definitions(pime_host PUBLIC
    UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS
)
target_compile_options(pime_host PRIVATE /utf-8 /W4 /permissive-)
target_link_libraries(pime_host PUBLIC pime_core
    PRIVATE advapi32 shlwapi ole32 bcrypt crypt32)

# ---------------------------------------------------------------------------
# TSF text service
# ---------------------------------------------------------------------------
add_library(pime_tsf SHARED
    src/tsf/dllmain.cpp
    src/tsf/pime_tsf.def
    src/tsf/pime_tsf.rc
    src/tsf/register.cpp
    src/tsf/text_service.cpp
    src/tsf/display_attr.cpp
)
target_compile_definitions(pime_tsf PRIVATE PIME_TSF_BUILD)
target_compile_options(pime_tsf PRIVATE /utf-8 /W4 /permissive-)
target_link_libraries(pime_tsf PRIVATE
    pime_host
    advapi32 shlwapi ole32 oleaut32 uuid user32 gdi32 shell32
)
set_target_properties(pime_tsf PROPERTIES
    OUTPUT_NAME "pime_tsf"
    PREFIX ""
)

# ---------------------------------------------------------------------------
# Native ml.infer backend: pime_ml_ime.dll (V3 IMEB0001 + V4 IMEB0002 AVX2)
# ---------------------------------------------------------------------------
add_library(pime_ml_ime SHARED
    src/backends/ime/ime_engine.c
    src/backends/ime/ime_engine_v4.c
    src/backends/ime/pime_ml_ime.c
)
target_include_directories(pime_ml_ime PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src/backends/ime"
    "${CMAKE_CURRENT_SOURCE_DIR}/../pime-core/include"
)
target_compile_definitions(pime_ml_ime PRIVATE
    PIME_SHARED PIME_CORE_BUILD _CRT_SECURE_NO_WARNINGS
)
target_compile_options(pime_ml_ime PRIVATE /utf-8 /W3 /O2 /arch:AVX2)
if(PIME_CLANG_CL)
    set_target_properties(pime_ml_ime PROPERTIES
        C_COMPILER_LAUNCHER
        "${CMAKE_COMMAND};-DCLANG_CL=${PIME_CLANG_CL};-P;${CMAKE_CURRENT_SOURCE_DIR}/cmake/ClangClLauncher.cmake;--"
    )
endif()
set_target_properties(pime_ml_ime PROPERTIES
    C_STANDARD 11
    OUTPUT_NAME "pime_ml_ime"
    PREFIX ""
)

# ---------------------------------------------------------------------------
# Engine process: owns pime-core for every host, hot-updatable on its own.
# ---------------------------------------------------------------------------
add_executable(pime_engine WIN32
    src/engine/engine_main.cpp
    src/engine/engine_clipboard.cpp
    src/engine/clipboard_io.cpp
    src/ui/candidate_window.cpp
)
target_compile_definitions(pime_engine PRIVATE
    UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(pime_engine PRIVATE /utf-8 /W4 /permissive-)
target_link_libraries(pime_engine PRIVATE
    pime_host ole32 user32 gdi32 imm32 shell32 shcore d2d1 dwrite windowscodecs
    comdlg32 winhttp crypt32 runtimeobject)
set_target_properties(pime_engine PROPERTIES
    OUTPUT_NAME "pime_engine"
    PREFIX ""
)

# ---------------------------------------------------------------------------
# Single front-end executable: settings UI by default, plus the installer,
# the headless kernel probe (--keys) and the test editor (--demo).
# ---------------------------------------------------------------------------
add_executable(pime WIN32
    src/app/main.cpp
    src/app/settings_window.cpp
    src/app/settings_draw.cpp
    src/app/settings_actions.cpp
    src/app/rime_dict.cpp
    src/app/pime.rc
    src/tsf/register.cpp
    src/demo/main.cpp
    src/cli/main.cpp
)
target_compile_definitions(pime PRIVATE
    UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(pime PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_options(pime PRIVATE /utf-8 /W4 /permissive-)
target_link_libraries(pime PRIVATE
    pime_host advapi32 shell32 comctl32 comdlg32 dwmapi uxtheme user32 gdi32
    ole32 oleaut32 uuid d2d1 dwrite)
set_target_properties(pime PROPERTIES OUTPUT_NAME "pime")

# ---------------------------------------------------------------------------
# Staging: dist/{pime.exe,pime_tsf.dll,pime_engine.exe} + dist/schemes/*
#
# Scheme packages are assembled by pime-public-plugin (tools/pack_schemes.py):
# a chain plus copies of the plugins it pins. Windows ships only the pinyin
# and english packages; other packages stay in the plugin repo and can be
# imported from the settings window.
# ---------------------------------------------------------------------------
set(PIME_PLUGIN_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../pime-public-plugin"
    CACHE PATH "pime-public-plugin checkout with assembled scheme packages")
set(PIME_SCHEME_DIST "${PIME_PLUGIN_DIR}/dist/schemes")
set(PIME_DEFAULT_SCHEMES pinyin english shuangpin-xiaohe shuangpin-ziranma shuangpin-microsoft shuangpin-sogou)

foreach(scheme IN LISTS PIME_DEFAULT_SCHEMES)
    if(NOT EXISTS "${PIME_SCHEME_DIST}/${scheme}/scheme.yaml")
        message(FATAL_ERROR
            "Scheme package '${scheme}' is not assembled under ${PIME_SCHEME_DIST}.\n"
            "Build it in ${PIME_PLUGIN_DIR} first:\n"
            "  cmake -S . -B build/wasm-ndk -G Ninja -DCMAKE_BUILD_TYPE=Release"
            " -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/wasm32-ndk.cmake\n"
            "  cmake --build build/wasm-ndk --target pime_schemes")
    endif()
endforeach()

set(PIME_STAGE_SCHEMES)
foreach(scheme IN LISTS PIME_DEFAULT_SCHEMES)
    list(APPEND PIME_STAGE_SCHEMES
        COMMAND "${CMAKE_COMMAND}"
                "-DSRC_DIR=${PIME_SCHEME_DIST}/${scheme}"
                "-DDST_DIR=${PIME_DIST_DIR}/schemes/${scheme}"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/StageDirectoryHardlink.cmake")
endforeach()

set(PIME_STAGE_PDICT)
if(EXISTS "${PIME_PLUGIN_DIR}/data/pinyin/pinyin.pdict")
    list(APPEND PIME_STAGE_PDICT
        COMMAND "${CMAKE_COMMAND}"
                "-DSRC_DIR=${PIME_PLUGIN_DIR}/data/pinyin"
                "-DDST_DIR=${PIME_DIST_DIR}/dicts"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/StageDirectoryHardlink.cmake")
endif()

add_custom_target(pime_dist ALL
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${PIME_DIST_DIR}"
    # Scheme packages are build inputs now: drop the whole directory so a
    # plugin removed from a package does not linger from an earlier build.
    COMMAND "${CMAKE_COMMAND}" -E rm -rf
            "${PIME_DIST_DIR}/plugins" "${PIME_DIST_DIR}/chains"
            "${PIME_DIST_DIR}/schemes"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/assets/mode_en.ico"
            "${CMAKE_CURRENT_SOURCE_DIR}/assets/mode_zh.ico"
            # Profile icon shown for this TIP in the system input flyout.
            "${CMAKE_CURRENT_SOURCE_DIR}/src/app/pime.ico"
            "${PIME_DIST_DIR}"
    ${PIME_STAGE_SCHEMES}
    ${PIME_STAGE_PDICT}
    COMMAND "${CMAKE_COMMAND}"
            "-DSOURCE=$<TARGET_FILE:pime_tsf>"
            "-DDEST_DIR=${PIME_DIST_DIR}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/StageBinary.cmake"
    COMMAND "${CMAKE_COMMAND}"
            "-DSOURCE=$<TARGET_FILE:pime>"
            "-DDEST_DIR=${PIME_DIST_DIR}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/StageBinary.cmake"
    COMMAND "${CMAKE_COMMAND}"
            "-DSOURCE=$<TARGET_FILE:pime_engine>"
            "-DDEST_DIR=${PIME_DIST_DIR}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/StageBinary.cmake"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${PIME_DIST_DIR}/backends"
    COMMAND "${CMAKE_COMMAND}"
            "-DSOURCE=$<TARGET_FILE:pime_ml_ime>"
            "-DDEST_DIR=${PIME_DIST_DIR}/backends"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/StageBinary.cmake"
    DEPENDS pime_tsf pime pime_engine pime_ml_ime
    COMMENT "Staging PIME into ${PIME_DIST_DIR}"
)

add_custom_target(pime_run
    COMMAND "${PIME_DIST_DIR}/pime.exe" --keys nihao --res "${PIME_DIST_DIR}"
    DEPENDS pime_dist
    COMMENT "Probe: nihao -> candidates")

# ---------------------------------------------------------------------------
# Automated host & end-to-end regression tests (CTest)
# ---------------------------------------------------------------------------
option(PIME_WIN_BUILD_TESTS "Build pime-win automated tests" ON)
if(PIME_WIN_BUILD_TESTS)
    enable_testing()
    add_executable(pime_win_tests
        tests/test_main.cpp
        src/app/rime_dict.cpp
        src/engine/clipboard_io.cpp
        src/ui/candidate_window.cpp
    )
    target_compile_definitions(pime_win_tests PRIVATE
        UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_include_directories(pime_win_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_compile_options(pime_win_tests PRIVATE /utf-8 /W4 /permissive-)
    target_link_libraries(pime_win_tests PRIVATE
        pime_host advapi32 shell32 ole32 user32 gdi32 imm32 shcore d2d1 dwrite
        dwmapi windowscodecs comdlg32 winhttp crypt32 runtimeobject)
    add_dependencies(pime_win_tests pime_dist)
    add_test(NAME pime_win_tests
        COMMAND pime_win_tests --res "${PIME_DIST_DIR}")

    add_executable(pime_win_bench
        tests/bench_main.cpp
        src/engine/clipboard_io.cpp
        src/ui/candidate_window.cpp
    )
    target_compile_definitions(pime_win_bench PRIVATE
        UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_include_directories(pime_win_bench PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_compile_options(pime_win_bench PRIVATE /utf-8 /W4 /permissive-)
    target_link_libraries(pime_win_bench PRIVATE
        pime_host advapi32 shell32 ole32 user32 gdi32 imm32 shcore d2d1 dwrite
        dwmapi windowscodecs comdlg32 winhttp crypt32 runtimeobject)
endif()
