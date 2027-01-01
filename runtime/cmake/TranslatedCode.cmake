# Every flag translated code is compiled with. This file is part of the compile fingerprint of an
# SDK (Launcher/SdkInfo.cmake): a change here makes every installed game compile again.

# The translator's explicit float casts are PPC single-precision rounding points.
# Fast-math may erase them and change guest-visible integer conversions.
set(MKW_TRANSLATED_PPC_FP_OPTIONS -fno-fast-math -ffp-contract=off)

# a macro, so the compiler checks run in and set variables of the calling directory.
macro(mkw_select_translated_options)
    set(MKW_TRANSLATED_VECTOR_OPTIONS -fno-slp-vectorize)
    if(MKW_PLATFORM_WINDOWS AND MKW_HOST_IS_X86_64 AND MINGW AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        include(CheckCXXCompilerFlag)
        check_cxx_compiler_flag("-mllvm -enable-ipra" MKW_SUPPORTS_TRANSLATED_IPRA)
        if(MKW_SUPPORTS_TRANSLATED_IPRA)
            # Pack adjacent register copies and keep live values across local helper calls.
            set(MKW_TRANSLATED_VECTOR_OPTIONS -fslp-vectorize "SHELL:-mllvm -enable-ipra")
        endif()
        if(MKW_TRANSLATED_X86_PROFILE STREQUAL "v4")
            # LLVM's greedy allocator rematerializes high XMM constants at nearly every cold call.
            check_cxx_compiler_flag("-O2 -mllvm -regalloc=basic" MKW_SUPPORTS_OPTIMIZED_BASIC_REGALLOC)
            if(MKW_SUPPORTS_OPTIMIZED_BASIC_REGALLOC)
                list(APPEND MKW_TRANSLATED_VECTOR_OPTIONS "SHELL:-mllvm -regalloc=basic")
            endif()
        endif()
    endif()
endmacro()

function(mkw_apply_translated_compile_options target)
    target_compile_options(${target} PRIVATE
        -O2 ${MKW_TRANSLATED_PPC_FP_OPTIONS} ${MKW_TRANSLATED_VECTOR_OPTIONS} -mllvm -hot-cold-split=true -w -pipe)
    # state-free bodies are System V on Windows, and Windows writes exception frames below RSP
    if(MKW_PLATFORM_WINDOWS)
        target_compile_options(${target} PRIVATE -mno-red-zone)
    endif()
    if(MKW_TRANSLATED_PGO_COMPILE_OPTIONS)
        target_compile_options(${target} PRIVATE ${MKW_TRANSLATED_PGO_COMPILE_OPTIONS})
    endif()
endfunction()

# Translated shards build for MKW_TRANSLATED_X86_PROFILE, which equals the runtime profile unless
# MKW_TRANSLATED_X86_CPU_PROFILE raises it. Applied where the baseline arch goes, so the default
# command line is unchanged.
function(mkw_apply_translated_arch target)
    if(NOT MKW_HOST_IS_X86_64)
        mkw_apply_baseline_arch(${target})
        return()
    endif()
    target_compile_options(${target} PRIVATE -march=x86-64-${MKW_TRANSLATED_X86_PROFILE})
    if(MKW_TRANSLATED_X86_PROFILE STREQUAL "v2")
        target_compile_definitions(${target} PRIVATE MKW_X86_CPU_PROFILE_V2=1)
    endif()
endfunction()

function(mkw_configure_translated_target target)
    mkw_configure_object_target(${target})
    target_compile_features(${target} PRIVATE cxx_std_20)
    target_compile_definitions(${target} PRIVATE MKW_TRANSLATED_CODE=1)
    mkw_apply_translated_compile_options(${target})
endfunction()
