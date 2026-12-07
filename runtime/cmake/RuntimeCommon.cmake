# The game-independent native runtime: mkw_runtime_common.
#
# Nothing here may depend on a particular game. The only per-game values the runtime reads (the
# SDA bases) arrive at link time through runtime/include/guest_sda_bases.h, and the translator's
# per-game sources (data_sections_init.cpp, guest_symbol_table.cpp, data_sections_init_blobs.S and
# the RuntimeConfig.h binding) compile in the product-side mkw_runtime_generated target in
# cmake/PublicProducts.cmake. That is what lets the precompiled native_prebuilt package carry these
# objects (cmake/NativePrebuiltExport.cmake harvests them, cmake/NativePrebuiltRuntime.cmake
# imports them), so the workspace root - where translator output lives - is deliberately not an
# include directory of this target: a runtime source that includes generated/ fails to compile here.
#
# Included from CMakeLists.txt before the translator shard manifest is read, because the
# maintainer's prebuilt export has no translation and stops right after this file.

function(mkw_apply_common_compile_options target)
    target_compile_options(${target} PRIVATE -O3 -ffast-math -w -pipe)
endfunction()

# Windows and Linux x86_64 share the x86-64-v3 floor that the CPU baseline object in
# PublicProducts.cmake checks. AArch64 builds are compiled locally for the host that will run
# them, so both Linux and Apple Silicon use the compiler's native CPU tuning rather than leaving
# target-specific performance on the table. Only the fixed x86-64-v3 floor is redistributable:
# objects tuned for the harvesting machine's CPU would fault on a different ARM64 core, so the
# runtime objects are only exported where MKW_RUNTIME_COMMON_REDISTRIBUTABLE is set.
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(AMD64|amd64|x86_64|X86_64)$")
    set(MKW_BASELINE_ARCH_FLAG -march=x86-64-v3)
    set(MKW_RUNTIME_COMMON_REDISTRIBUTABLE TRUE)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
    set(MKW_BASELINE_ARCH_FLAG -mcpu=native)
    set(MKW_RUNTIME_COMMON_REDISTRIBUTABLE FALSE)
else()
    set(MKW_BASELINE_ARCH_FLAG "")
    set(MKW_RUNTIME_COMMON_REDISTRIBUTABLE FALSE)
endif()

# The compile context every runtime-side object shares: mkw_runtime_common here and the
# per-game mkw_runtime_generated target in PublicProducts.cmake, whose sources were compiled
# inside mkw_runtime_common until they were split out, so both see identical headers/defines.
function(mkw_configure_runtime_compile target)
    target_include_directories(${target} PRIVATE
        "${MKW_RUNTIME_SOURCE_DIR}/include"
        "${MKW_RUNTIME_SOURCE_DIR}/src"
        "${MKW_RUNTIME_SOURCE_DIR}/../aurora-main/include")
    target_compile_definitions(${target} PRIVATE
        TARGET_PC)
    set_target_properties(${target} PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
    target_compile_features(${target} PRIVATE cxx_std_20)
    target_compile_definitions(${target} PRIVATE
        SDL_MAIN_HANDLED
        _DISABLE_STRING_ANNOTATION _DISABLE_VECTOR_ANNOTATION)
    target_link_libraries(${target} PRIVATE
        aurora::gx aurora::pad aurora::si aurora::vi aurora::mtx)
    target_link_libraries(${target} PRIVATE mkw_platform mkw::pugixml mkw::toml11 mkw::cryptopp)
    if(MKW_PLATFORM_WINDOWS)
        target_link_libraries(${target} PRIVATE shell32 windowsapp)
    elseif(MKW_PLATFORM_LINUX)
        # ${CMAKE_DL_LIBS} for music_attenuation.cpp's dlopen of libdbus-1 (MPRIS
        # media monitoring). Empty string on glibc >= 2.34 where dl* is in libc.
        target_link_libraries(${target} PRIVATE mkw::libco ${CMAKE_DL_LIBS})
    endif()
    if(MKW_CPPWINRT_INCLUDE_DIR)
        if(NOT EXISTS "${MKW_CPPWINRT_INCLUDE_DIR}/winrt/base.h")
            message(FATAL_ERROR
                "MKW_CPPWINRT_INCLUDE_DIR does not contain winrt/base.h: ${MKW_CPPWINRT_INCLUDE_DIR}")
        endif()
        target_include_directories(${target} PRIVATE "${MKW_CPPWINRT_INCLUDE_DIR}")
    endif()
endfunction()

# Imported from the precompiled package instead (cmake/NativePrebuiltRuntime.cmake).
if(TARGET mkw_runtime_common)
    return()
endif()

add_library(mkw_runtime_common OBJECT ${SOURCES})
mkw_configure_runtime_compile(mkw_runtime_common)

# Keep runtime unity units small and semantically related. The old generated-TU
# batch size put all 57 native runtime sources into one memory-heavy compiler job.
foreach(source IN LISTS SOURCES)
    get_filename_component(source_name "${source}" NAME_WE)
    string(REPLACE "\\" "/" source_normalized "${source}")
    if(source_normalized MATCHES "/hle/gx/")
        set(runtime_group "gx_bridge")
    elseif(source_name MATCHES "network|socket|dns|dwc|ios")
        set(runtime_group "network_ios")
    elseif(source_name MATCHES "os_|system|memory|fiber|scheduler")
        set(runtime_group "guest_system")
    elseif(source_name MATCHES "debug|trace|prof")
        set(runtime_group "diagnostics")
    else()
        string(SHA256 source_hash "${source_name}")
        string(SUBSTRING "${source_hash}" 0 4 source_hash_prefix)
        math(EXPR runtime_bucket "0x${source_hash_prefix} % 8")
        set(runtime_group "runtime_${runtime_bucket}")
    endif()
    set_source_files_properties("${source}" PROPERTIES UNITY_GROUP "${runtime_group}")
endforeach()
# These translation units implement guest-visible floating-point bit
# semantics.  Keep them out of the fast-math runtime unity groups and apply
# the same contraction/rounding policy as translated PPC shards.
set(MKW_PPC_SEMANTIC_RUNTIME_SOURCES
    "${MKW_RUNTIME_SOURCE_DIR}/src/ppc_helpers.cpp"
    "${MKW_RUNTIME_SOURCE_DIR}/src/fpu_helpers.cpp")
set_source_files_properties(${MKW_PPC_SEMANTIC_RUNTIME_SOURCES} PROPERTIES
    SKIP_UNITY_BUILD_INCLUSION ON
    SKIP_PRECOMPILE_HEADERS ON
    COMPILE_OPTIONS "${MKW_TRANSLATED_PPC_FP_OPTIONS}")
set_target_properties(mkw_runtime_common PROPERTIES UNITY_BUILD ON UNITY_BUILD_MODE GROUP)
target_precompile_headers(mkw_runtime_common PRIVATE "${MKW_RUNTIME_SOURCE_DIR}/include/mkw_pch.h")
mkw_apply_common_compile_options(mkw_runtime_common)
if(MKW_BASELINE_ARCH_FLAG)
    target_compile_options(mkw_runtime_common PRIVATE ${MKW_BASELINE_ARCH_FLAG})
endif()
