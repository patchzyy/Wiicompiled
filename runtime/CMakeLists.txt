cmake_minimum_required(VERSION 3.25)

# Dawn's pinned macOS artifacts target 12.0. Set the same floor before project()
# initializes the Apple toolchain so direct developer CMake invocations cannot
# accidentally inherit the running SDK's deployment version. This cache entry
# is harmless on non-Apple platforms and remains overridable by a caller.
if(NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "12.0" CACHE STRING
        "Minimum macOS version supported by WiiCompiled" FORCE)
endif()
project(WiiCompiled LANGUAGES C CXX)

if(NOT CMAKE_CXX_COMPILER_ID MATCHES "^(Clang|AppleClang)$" OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "WiiCompiled requires a 64-bit Clang toolchain")
endif()

if(APPLE AND CMAKE_OSX_ARCHITECTURES)
    list(LENGTH CMAKE_OSX_ARCHITECTURES MKW_OSX_ARCHITECTURE_COUNT)
    if(MKW_OSX_ARCHITECTURE_COUNT GREATER 1)
        message(FATAL_ERROR
            "WiiCompiled supports one macOS architecture per build directory; "
            "configure separate arm64 and x86_64 build directories")
    endif()
    list(GET CMAKE_OSX_ARCHITECTURES 0 _mkw_osx_arch)
    set(CMAKE_SYSTEM_PROCESSOR "${_mkw_osx_arch}" CACHE STRING "Target processor architecture" FORCE)
    set(CMAKE_SYSTEM_PROCESSOR "${_mkw_osx_arch}")
endif()

if(WIN32 AND MINGW AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(AMD64|amd64|x86_64|X86_64)$")
    set(MKW_PLATFORM_WINDOWS TRUE)
elseif(APPLE AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(AMD64|amd64|x86_64|X86_64|arm64|ARM64)$")
    set(MKW_PLATFORM_MACOS TRUE)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(AMD64|amd64|x86_64|X86_64)$")
        set(MKW_PLATFORM_MACOS_X86_64 TRUE)
    else()
        set(MKW_PLATFORM_MACOS_ARM64 TRUE)
    endif()
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(AMD64|amd64|x86_64|X86_64|aarch64|arm64|ARM64)$")
    set(MKW_PLATFORM_LINUX TRUE)
else()
    message(FATAL_ERROR
        "WiiCompiled supports 64-bit LLVM-MinGW Clang on Windows, native Linux x86_64/aarch64, or Apple Clang on macOS x86_64/arm64")
endif()

if(MKW_PLATFORM_WINDOWS)
    # CMake and Ninja write response files with Windows quoting, but clang tokenizes them with
    # POSIX rules by default, where a bare apostrophe in a path opens a quoted span.
    add_link_options(--rsp-quoting=windows)
endif()

if(NOT CMAKE_BUILD_TYPE STREQUAL "Release")
    message(FATAL_ERROR "WiiCompiled only supports Release builds")
endif()

option(MKW_BUILD_SDK "Build the native SDK for one processor level" OFF)
if(MKW_BUILD_SDK AND MKW_PLATFORM_WINDOWS)
    # apply to fastgen and every locally built dependency, including SDL
    add_link_options(-Wl,--no-insert-timestamp)
endif()
option(MKW_BUILD_PSQ_TESTS "Build focused PSQ ISA tests" OFF)
option(MKW_BUILD_AURORA_TESTS "Build integrated Aurora regression tests" OFF)
set(MKW_X86_CPU_PROFILE "v3" CACHE STRING
    "Minimum x86-64 CPU profile (v2 or v3)")
set_property(CACHE MKW_X86_CPU_PROFILE PROPERTY STRINGS v2 v3)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(AMD64|amd64|x86_64|X86_64)$" AND
   NOT MKW_X86_CPU_PROFILE MATCHES "^(v2|v3)$")
    message(FATAL_ERROR "MKW_X86_CPU_PROFILE must be v2 or v3 (got '${MKW_X86_CPU_PROFILE}')")
endif()

# an SDK is used on other computers than the one that built it, so it picks a fixed level.
set(MKW_ARM_CPU "native" CACHE STRING "ARM CPU to build for (native, apple-m1 or armv8-a)")
set_property(CACHE MKW_ARM_CPU PROPERTY STRINGS native apple-m1 armv8-a)
if(NOT MKW_ARM_CPU MATCHES "^(native|apple-m1|armv8-a)$")
    message(FATAL_ERROR "MKW_ARM_CPU must be native, apple-m1 or armv8-a (got '${MKW_ARM_CPU}')")
endif()

option(MKW_PLATFORM_TESTS_ONLY "Build host-platform tests without graphics dependencies or game assets" OFF)
include("${CMAKE_CURRENT_LIST_DIR}/cmake/HostLibraries.cmake")
if(MKW_PLATFORM_TESTS_ONLY)
    add_compile_definitions(NOMINMAX)
    include("${CMAKE_CURRENT_LIST_DIR}/cmake/PlatformTests.cmake")
    return()
endif()

# Preprocessor definitions that belong to this project's own code and to nothing
# else. They are applied directory-scoped, immediately after the aurora
# add_subdirectory() call, so every target created afterwards inherits them while
# aurora-main and its third-party tree stay unaffected.
set(MKW_PROJECT_COMPILE_DEFINITIONS NOMINMAX)

set(CMAKE_CXX_STANDARD 17)

# The two Crypto++ configuration macros are load-bearing for ABI: they shape the
# structs and inline code the headers generate, so a first-party TU including
# <cryptopp/...> must see exactly what the archive was compiled with.
set(MKW_CRYPTOPP_INTERFACE_DEFINITIONS CRYPTOPP_DISABLE_ASM CRYPTOPP_NO_GLOBAL_BYTE)

# Runtime configuration is real TOML, parsed by toml11 rather than a project-
# specific line parser. Keep it header-only and vendored so disconnected release
# builds have exactly the same parser as developer builds.
add_library(mkw_toml11 INTERFACE)
add_library(mkw::toml11 ALIAS mkw_toml11)
target_include_directories(mkw_toml11 SYSTEM INTERFACE third_party/toml11)
target_compile_features(mkw_toml11 INTERFACE cxx_std_17)

# Wii ES signatures use the standard binary-field sect233r1 curve. Crypto++
# supplies that curve, SHA-1, ECDSA and an OS-seeded CSPRNG. The complete 8.9.0
# source distribution is vendored. Assembly and algorithm-specific SIMD units
# are disabled to keep the library portable and independent of the runtime's
# x86-64-v3 policy; the static linker retains only the algorithms we reference.
file(GLOB MKW_CRYPTOPP_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_LIST_DIR}/third_party/cryptopp/*.cpp")
list(FILTER MKW_CRYPTOPP_SOURCES EXCLUDE REGEX
    "/(adhoc|bench[123]|datatest|dlltest|fipsalgt|fipstest|pch|regtest[1234]|simple|test|validat[0-9]+)\\.cpp$")
list(FILTER MKW_CRYPTOPP_SOURCES EXCLUDE REGEX
    "(_avx|_ppc|_simd|_sse)\\.cpp$")
add_library(mkw_cryptopp STATIC ${MKW_CRYPTOPP_SOURCES})
add_library(mkw::cryptopp ALIAS mkw_cryptopp)
target_include_directories(mkw_cryptopp SYSTEM PUBLIC third_party)
target_compile_features(mkw_cryptopp PUBLIC cxx_std_17)
target_compile_definitions(mkw_cryptopp PUBLIC ${MKW_CRYPTOPP_INTERFACE_DEFINITIONS})
target_compile_options(mkw_cryptopp PRIVATE -w)
set_target_properties(mkw_cryptopp PROPERTIES UNITY_BUILD OFF)

# TLS for non-Windows guest network HLE (runtime/src/hle/net/network_ssl.cpp) - the Windows path
# uses Schannel (a Windows-only OS API), which has no equivalent on Linux/Android, so this project
# needs its own TLS library there. mbed TLS was chosen over OpenSSL specifically because it cross-
# compiles cleanly for Android with nothing beyond a plain C toolchain (no perl/asm build-script
# dependency the way OpenSSL's build has), matching how this project already prefers toolchain-
# simple libraries (see Crypto++ above, similarly stripped of ASM/SIMD for portability).
# The build fetches a pinned upstream tarball with a checked SHA-256.
# Bump both values in cmake/MbedTLSPin.cmake when updating; the hash comes from
# upstream's signed `mbedtls-<version>-sha256sum.txt` release asset.
#
# The alias exists on every platform so the link lines stay
# platform-independent, but it is only populated where network_ssl.cpp actually compiles the mbed
# TLS path (`#ifndef _WIN32`). Windows keeps Schannel and must not fetch anything: its builds run
# with FETCHCONTENT_FULLY_DISCONNECTED=ON against the offline dependency set prepared by
# Launcher/Prepare-Dependencies.ps1, so an unconditional fetch would fail a clean configure there
# and would also add a dependency Windows never links.
add_library(mkw_mbedtls INTERFACE)
add_library(mkw::mbedtls ALIAS mkw_mbedtls)
if(NOT MKW_PLATFORM_WINDOWS)
    include("${CMAKE_CURRENT_LIST_DIR}/cmake/MbedTLSPin.cmake")
    include(FetchContent)
    FetchContent_Declare(mkw_mbedtls_upstream
        URL "https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-${MKW_MBEDTLS_VERSION}/mbedtls-${MKW_MBEDTLS_VERSION}.tar.bz2"
        URL_HASH SHA256=${MKW_MBEDTLS_SHA256}
        DOWNLOAD_EXTRACT_TIMESTAMP FALSE
    )
    # Subproject mode already disables testing and codegen; it still enables programs.
    set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
    set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
    set(MBEDTLS_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)
    set(DISABLE_PACKAGE_CONFIG_AND_INSTALL ON CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(mkw_mbedtls_upstream)
    target_link_libraries(mkw_mbedtls INTERFACE MbedTLS::mbedtls MbedTLS::mbedx509 MbedTLS::mbedcrypto)
endif()

set(MKW_CPPWINRT_INCLUDE_DIR "" CACHE PATH "Optional self-contained C++/WinRT include directory")

set(MKW_AURORA_DIR "${CMAKE_CURRENT_LIST_DIR}/../aurora-main" CACHE PATH
    "Aurora source directory")
if(NOT EXISTS "${MKW_AURORA_DIR}/CMakeLists.txt"
        OR NOT EXISTS "${MKW_AURORA_DIR}/include/aurora/aurora.h")
    message(FATAL_ERROR
        "Aurora sources are missing at ${MKW_AURORA_DIR}. From the repository root, run "
        "git submodule update --init --recursive, or set MKW_AURORA_DIR to an initialized Aurora checkout.")
endif()

# The translator's explicit float casts are PPC single-precision rounding points.
# Fast-math may erase them and change guest-visible integer conversions.
set(MKW_PPC_FP_OPTIONS -fno-fast-math -ffp-contract=off)

set(MKW_PPC_SEMANTIC_RUNTIME_SOURCES
    "${CMAKE_CURRENT_LIST_DIR}/src/ppc_helpers.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/fpu_helpers.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/ppc_quantized.cpp")
set_source_files_properties(${MKW_PPC_SEMANTIC_RUNTIME_SOURCES} PROPERTIES
    SKIP_UNITY_BUILD_INCLUSION ON
    SKIP_PRECOMPILE_HEADERS ON
    COMPILE_OPTIONS "${MKW_PPC_FP_OPTIONS}")
# Match the optimization policy of the translated callers as well as their FP policy.
set_property(SOURCE "${CMAKE_CURRENT_LIST_DIR}/src/ppc_quantized.cpp" APPEND PROPERTY
    COMPILE_OPTIONS -O2 -fno-slp-vectorize)

# ----------------------------------------------------------------------
# Third-party: aurora-main (provides SDL3 + GPU backends)
# ----------------------------------------------------------------------
set(DAWN_ENABLE_D3D11 OFF CACHE BOOL "" FORCE)
if(MKW_PLATFORM_WINDOWS)
    set(DAWN_ENABLE_D3D12 ON CACHE BOOL "" FORCE)
    set(DAWN_ENABLE_VULKAN ON CACHE BOOL "" FORCE)
    set(DAWN_ENABLE_METAL OFF CACHE BOOL "" FORCE)
    set(TINT_BUILD_HLSL_WRITER ON CACHE BOOL "" FORCE)
elseif(MKW_PLATFORM_MACOS)
    set(DAWN_ENABLE_D3D12 OFF CACHE BOOL "" FORCE)
    set(DAWN_ENABLE_VULKAN OFF CACHE BOOL "" FORCE)
    set(DAWN_ENABLE_METAL ON CACHE BOOL "" FORCE)
    set(TINT_BUILD_HLSL_WRITER OFF CACHE BOOL "" FORCE)
else()
    set(DAWN_ENABLE_D3D12 OFF CACHE BOOL "" FORCE)
    set(DAWN_ENABLE_VULKAN ON CACHE BOOL "" FORCE)
    set(DAWN_ENABLE_METAL OFF CACHE BOOL "" FORCE)
    set(TINT_BUILD_HLSL_WRITER OFF CACHE BOOL "" FORCE)
endif()
set(DAWN_BUILD_SAMPLES OFF CACHE BOOL "" FORCE)
set(DAWN_BUILD_TESTS OFF CACHE BOOL "" FORCE)

# Provide a tiny stub for DXProgrammableCapture when the SDK/PIX headers are
# missing (common on MinGW). Dawn only includes the header; no symbols are
# referenced when PIX isn't present.
if(MKW_PLATFORM_WINDOWS)
    set(MKW_DX_STUB_DIR "${CMAKE_BINARY_DIR}/aurora_dx_stubs")
    if(NOT EXISTS "${MKW_DX_STUB_DIR}/DXProgrammableCapture.h")
        file(MAKE_DIRECTORY ${MKW_DX_STUB_DIR})
        file(WRITE "${MKW_DX_STUB_DIR}/DXProgrammableCapture.h"
"#pragma once\n// Stubbed PIX capture header for Dawn; no functionality when PIX isn't present.\n")
    endif()
endif()
# Deliberately NOT injected project-wide. Only a from-source Dawn build ever
# includes DXProgrammableCapture.h, and this tree consumes Dawn as a prebuilt
# package (AURORA_DAWN_PROVIDER=package), so the old
# include_directories()/add_compile_options(-I...) pair only added a dead
# -I to every one of the ~500 third-party and runtime compile lines. The
# aurora_* targets that do want it get it from the
# target_include_directories() call further down; a from-source Dawn build
# should add it to the Dawn targets the same way.

# Keep SDL3 lean when aurora is enabled.
set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_TEST OFF CACHE BOOL "" FORCE)

# Aurora components the runtime does not use. They would otherwise fetch
# extra dependencies at configure time, which offline builds cannot do.
set(AURORA_ENABLE_TESTS ${MKW_BUILD_AURORA_TESTS} CACHE BOOL "" FORCE)
set(AURORA_ENABLE_EXAMPLES OFF CACHE BOOL "" FORCE)
set(AURORA_ENABLE_DVD OFF CACHE BOOL "" FORCE)
set(AURORA_ENABLE_THP OFF CACHE BOOL "" FORCE)
set(AURORA_ENABLE_RMLUI OFF CACHE BOOL "" FORCE)
set(AURORA_ENABLE_CARD OFF CACHE BOOL "" FORCE)
# The runtime implements the Wii SDK itself; Aurora stays on its GameCube SDK.
set(AURORA_TARGET_RVL OFF CACHE BOOL "" FORCE)
# Every dependency comes from the pinned sources, never the build host.
set(AURORA_USE_SYSTEM_DEPENDENCIES OFF CACHE BOOL "" FORCE)

# MinGW/WSL can choke on SDL precompiled headers; disable PCH for aurora/SDL.
set(CMAKE_DISABLE_PRECOMPILE_HEADERS ON)
if(APPLE)
    include("${CMAKE_CURRENT_LIST_DIR}/cmake/MacOSThreads.cmake")
endif()

# Isolate aurora build products to a subdirectory under the main build dir.
add_subdirectory(${MKW_AURORA_DIR} ${CMAKE_BINARY_DIR}/aurora-build EXCLUDE_FROM_ALL)
set(CMAKE_DISABLE_PRECOMPILE_HEADERS OFF)
if(APPLE AND NOT has_jthread)
    target_compile_definitions(aurora_core PRIVATE _LIBCPP_ENABLE_EXPERIMENTAL)
    if(TARGET aurora_gx)
        target_compile_definitions(aurora_gx PRIVATE _LIBCPP_ENABLE_EXPERIMENTAL)
    endif()
    # Aurora tests also compile worker sources directly.
    if(TARGET render_worker_tests)
        set_property(DIRECTORY "${MKW_AURORA_DIR}/tests" APPEND PROPERTY
            COMPILE_DEFINITIONS _LIBCPP_ENABLE_EXPERIMENTAL)
    endif()
endif()

# Keep upstream Aurora split: several sources intentionally use file-local
# names that collide under this repo's aggressive unity build settings.
set(AURORA_TARGETS aurora_core aurora_gx aurora_pad aurora_si aurora_mtx aurora_vi)
foreach(t ${AURORA_TARGETS})
    if(TARGET ${t})
        set_target_properties(${t} PROPERTIES UNITY_BUILD OFF)
        target_compile_options(${t} PRIVATE -O3 -ffast-math -w -pipe)
        if(MKW_PLATFORM_WINDOWS)
            target_include_directories(${t} PRIVATE ${MKW_DX_STUB_DIR})
        endif()
        # Aurora's own sources include Windows headers and call std::min/max;
        # they relied on the old project-wide NOMINMAX that no longer leaks
        # into this subtree, so the define is applied per target here.
        target_compile_definitions(${t} PRIVATE NOMINMAX)
    endif()
endforeach()

# Everything from here down is this project's own code, so this is where the
# project definitions enter the directory scope. A directory-scoped definition
# seeds the COMPILE_DEFINITIONS of targets as they are created, which means:
#   * aurora-main and its third-party tree were added above -> unaffected;
#   * the runtime library is created below (RuntimeLibrary.cmake is include()d,
#     not add_subdirectory()d, so it shares this directory scope) -> it picks
#     the definitions up.
if(MKW_PROJECT_COMPILE_DEFINITIONS)
    add_compile_definitions(${MKW_PROJECT_COMPILE_DEFINITIONS})
endif()

# Runtime sources. CONFIGURE_DEPENDS costs one glob re-check per build (measured
# at ~55 ms across the 100+ globs this build already re-verifies for SDL), and it
# buys correctness: without it, a newly added src/*.cpp that is not referenced by
# a registration file is silently never compiled and never errors. The stale-glob
# failure mode is worth far more than the milliseconds.
file(GLOB_RECURSE SOURCES LIST_DIRECTORIES false RELATIVE "${CMAKE_CURRENT_LIST_DIR}" CONFIGURE_DEPENDS "src/*.cpp")
# src/games/<first three letters of the game id>/ only goes into that game, see GameFolders.cmake
list(FILTER SOURCES EXCLUDE REGEX "^src/games/")
list(TRANSFORM SOURCES PREPEND "${CMAKE_CURRENT_LIST_DIR}/")
if(MKW_PLATFORM_MACOS)
    list(REMOVE_ITEM SOURCES "${CMAKE_CURRENT_LIST_DIR}/src/guest_flat_memory.cpp")
    if(MKW_PLATFORM_MACOS_ARM64)
        # HostContext's Apple Silicon backend is implemented in a small assembly
        # companion. It must be part of the product runtime as well as the
        # standalone context test; otherwise the final executable is missing
        # mkw_co_init/mkw_co_switch at link time.
        enable_language(ASM)
        list(APPEND SOURCES "${CMAKE_CURRENT_LIST_DIR}/src/platform/macos/co_switch.S")
    endif()
else()
    list(REMOVE_ITEM SOURCES "${CMAKE_CURRENT_LIST_DIR}/src/guest_flat_memory_macos.cpp")
endif()
set(MKW_PLATFORM_SOURCE "${CMAKE_CURRENT_LIST_DIR}/src/platform/host_platform.cpp")
# The host ISA guard is the one translation unit that must not receive the
# x86-64-v3 flags, so it gets its own object library instead of riding along in
# the runtime library. See cmake/Sdk.cmake and the file's own header.
set(MKW_CPU_BASELINE_SOURCE "${CMAKE_CURRENT_LIST_DIR}/src/host_cpu_baseline.cpp")
list(REMOVE_ITEM SOURCES ${MKW_CPU_BASELINE_SOURCE} ${MKW_PLATFORM_SOURCE})

option(MKW_BUILD_PLATFORM_TESTS "Register the host-platform tests beside the runtime" ON)
if(MKW_BUILD_PLATFORM_TESTS)
    include("${CMAKE_CURRENT_LIST_DIR}/cmake/PlatformTests.cmake")
endif()

set(MKW_RUNTIME_SOURCE_DIR "${CMAKE_CURRENT_LIST_DIR}")
include("${CMAKE_CURRENT_LIST_DIR}/cmake/RuntimeLibrary.cmake")

if(MKW_BUILD_SDK)
    mkw_add_runtime_library(mkw_runtime ${SOURCES})
    set_target_properties(mkw_runtime PROPERTIES EXCLUDE_FROM_ALL ON)
    # every game folder gets its own archive beside it
    set(MKW_RUNTIME_GAMES "")
    mkw_game_folders(_game_folders "${CMAKE_CURRENT_LIST_DIR}/src/games")
    foreach(_game IN LISTS _game_folders)
        mkw_game_sources(_game_sources "${CMAKE_CURRENT_LIST_DIR}/src/games/${_game}")
        if(NOT _game_sources)
            continue()
        endif()
        mkw_add_runtime_library(mkw_runtime_${_game} ${_game_sources})
        set_target_properties(mkw_runtime_${_game} PROPERTIES EXCLUDE_FROM_ALL ON)
        add_dependencies(mkw_runtime mkw_runtime_${_game})
        list(APPEND MKW_RUNTIME_GAMES ${_game})
    endforeach()
    include("${CMAKE_CURRENT_LIST_DIR}/cmake/Sdk.cmake")
endif()

if(MKW_PLATFORM_MACOS)
    # Compile-only audit of native runtime sources.
    set(_all_game_sources "")
    mkw_game_folders(_game_folders "${CMAKE_CURRENT_LIST_DIR}/src/games")
    foreach(_game IN LISTS _game_folders)
        mkw_game_sources(_game_sources "${CMAKE_CURRENT_LIST_DIR}/src/games/${_game}")
        list(APPEND _all_game_sources ${_game_sources})
    endforeach()
    add_library(mkw_macos_native_compile OBJECT ${SOURCES} ${_all_game_sources})
    target_include_directories(mkw_macos_native_compile PRIVATE
        "${CMAKE_CURRENT_LIST_DIR}/include" "${CMAKE_CURRENT_LIST_DIR}/src"
        "${CMAKE_CURRENT_LIST_DIR}/.." "${MKW_AURORA_DIR}/include")
    target_compile_features(mkw_macos_native_compile PRIVATE cxx_std_20)
    target_compile_definitions(mkw_macos_native_compile PRIVATE SDL_MAIN_HANDLED TARGET_PC)
    target_link_libraries(mkw_macos_native_compile PRIVATE
        aurora::gx aurora::pad aurora::si aurora::vi aurora::mtx
        mkw::toml11 mkw::cryptopp mkw::mbedtls)
    if(MKW_PLATFORM_MACOS_X86_64)
        target_link_libraries(mkw_macos_native_compile PRIVATE mkw::libco)
        target_compile_options(mkw_macos_native_compile PRIVATE
            -march=x86-64-${MKW_X86_CPU_PROFILE})
        if(MKW_X86_CPU_PROFILE STREQUAL "v2")
            target_compile_definitions(mkw_macos_native_compile PRIVATE MKW_X86_CPU_PROFILE_V2=1)
        endif()
    endif()
    set_target_properties(mkw_macos_native_compile PROPERTIES UNITY_BUILD OFF)
endif()
add_custom_target(mkw_platform_paths_check DEPENDS mkw_platform)
