# The native runtime (runtime/src) as static archives for the SDK: mkw_runtime and one
# mkw_runtime_<folder> per src/games folder with code.

include("${CMAKE_CURRENT_LIST_DIR}/GameFolders.cmake")

if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(AMD64|amd64|x86_64|X86_64)$")
    set(MKW_HOST_IS_X86_64 TRUE)
else()
    set(MKW_HOST_IS_X86_64 FALSE)
endif()

# Windows, Linux and Intel macOS x86_64 use the selected profile. AArch64
# builds are compiled locally for the host that will run them, so both Linux
# and Apple Silicon use the compiler's native CPU tuning rather than leaving
# target-specific performance on the table. MKW_ARM_CPU picks a fixed level instead.
# MKW_CPU_PROFILE names the result.
if(MKW_HOST_IS_X86_64)
    set(MKW_CPU_PROFILE "${MKW_X86_CPU_PROFILE}")
    set(MKW_BASELINE_ARCH_FLAG -march=x86-64-${MKW_X86_CPU_PROFILE})
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
    set(MKW_CPU_PROFILE "${MKW_ARM_CPU}")
    if(MKW_ARM_CPU STREQUAL "armv8-a")
        set(MKW_BASELINE_ARCH_FLAG -march=armv8-a)
    else()
        set(MKW_BASELINE_ARCH_FLAG -mcpu=${MKW_ARM_CPU})
    endif()
else()
    set(MKW_CPU_PROFILE native)
    set(MKW_BASELINE_ARCH_FLAG "")
endif()

if(MKW_PLATFORM_MACOS)
    find_library(MKW_COREAUDIO_FRAMEWORK CoreAudio REQUIRED)
endif()

function(mkw_apply_common_compile_options target)
    target_compile_options(${target} PRIVATE -O3 -ffast-math -w -pipe)
endfunction()

function(mkw_apply_baseline_arch target)
    if(MKW_BASELINE_ARCH_FLAG)
        target_compile_options(${target} PRIVATE ${MKW_BASELINE_ARCH_FLAG})
        if(MKW_X86_CPU_PROFILE STREQUAL "v2")
            target_compile_definitions(${target} PRIVATE MKW_X86_CPU_PROFILE_V2=1)
        endif()
    endif()
endfunction()

function(mkw_configure_object_target target)
    target_include_directories(${target} PRIVATE
        "${MKW_RUNTIME_SOURCE_DIR}/include"
        "${MKW_RUNTIME_SOURCE_DIR}/src"
        "${MKW_AURORA_DIR}/include")
    target_compile_definitions(${target} PRIVATE
        TARGET_PC)
    set_target_properties(${target} PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
endfunction()

function(mkw_runtime_link_dependencies target)
    target_link_libraries(${target} PRIVATE
        aurora::gx aurora::pad aurora::si aurora::vi aurora::mtx)
    target_link_libraries(${target} PRIVATE mkw_platform mkw::toml11 mkw::cryptopp mkw::mbedtls)
    if(MKW_PLATFORM_WINDOWS)
        target_link_libraries(${target} PRIVATE shell32 windowsapp bthprops advapi32 cfgmgr32)
    elseif(MKW_PLATFORM_LINUX OR MKW_PLATFORM_MACOS_X86_64)
        # ${CMAKE_DL_LIBS} for music_attenuation.cpp's dlopen of libdbus-1 (MPRIS
        # media monitoring). Empty on platforms where dl* is already in libc/libSystem.
        target_link_libraries(${target} PRIVATE mkw::libco ${CMAKE_DL_LIBS})
    endif()
    if(MKW_PLATFORM_MACOS)
        # CoreAudio framework is required for automatic music muting on macOS.
        target_link_libraries(${target} PRIVATE "${MKW_COREAUDIO_FRAMEWORK}")
        if(MKW_PLATFORM_MACOS_X86_64)
            # libco is used by Intel macOS. Apple Silicon uses the local
            # x18-safe assembly backend and therefore does not define mkw::libco.
            target_link_libraries(${target} PRIVATE mkw::libco)
        endif()
    endif()
endfunction()

function(mkw_add_runtime_library target)
    set(_sources ${ARGN})
    add_library(${target} STATIC ${_sources})
    mkw_configure_object_target(${target})
    target_compile_features(${target} PRIVATE cxx_std_20)
    target_compile_definitions(${target} PRIVATE
        SDL_MAIN_HANDLED
        _DISABLE_STRING_ANNOTATION _DISABLE_VECTOR_ANNOTATION)
    mkw_runtime_link_dependencies(${target})

    if(MKW_CPPWINRT_INCLUDE_DIR)
        if(NOT EXISTS "${MKW_CPPWINRT_INCLUDE_DIR}/winrt/base.h")
            message(FATAL_ERROR
                "MKW_CPPWINRT_INCLUDE_DIR does not contain winrt/base.h: ${MKW_CPPWINRT_INCLUDE_DIR}")
        endif()
        target_include_directories(${target} PRIVATE "${MKW_CPPWINRT_INCLUDE_DIR}")
    endif()

    # Keep runtime unity units small and semantically related. The old generated-TU
    # batch size put all 57 native runtime sources into one memory-heavy compiler job.
    foreach(source IN LISTS _sources)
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
    # this one defines the device property guids itself
    set_source_files_properties("${MKW_RUNTIME_SOURCE_DIR}/src/controller_speakers.cpp"
        PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)
    # PPC semantic sources are excluded from unity/PCH and configured in CMakeLists.txt.
    set_target_properties(${target} PROPERTIES UNITY_BUILD ON UNITY_BUILD_MODE GROUP)
    target_precompile_headers(${target} PRIVATE "${MKW_RUNTIME_SOURCE_DIR}/include/mkw_pch.h")
    mkw_apply_common_compile_options(${target})
    mkw_apply_baseline_arch(${target})
endfunction()
