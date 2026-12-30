# the runtime archive is shared across games. only game glue and translated
# code include the project-specific guest symbol bindings.
set(MKW_GAME_DATA_SOURCES "${MKW_RUNTIME_SOURCE_DIR}/../generated/guest_symbols.inc")
set(DSP_PROGRAMS_FILE "${MKW_RUNTIME_SOURCE_DIR}/../generated/dsp_programs.cpp")
if(EXISTS "${DSP_PROGRAMS_FILE}")
    list(APPEND MKW_GAME_DATA_SOURCES "${DSP_PROGRAMS_FILE}")
else()
    list(APPEND MKW_GAME_DATA_SOURCES "${MKW_RUNTIME_SOURCE_DIR}/cmake/dsp_programs_stub.cpp")
endif()
set(DATA_INIT_FILE "${MKW_RUNTIME_SOURCE_DIR}/../generated/data_sections_init.cpp")
set(DATA_INIT_BLOB_ASM "${MKW_RUNTIME_SOURCE_DIR}/../generated/data_sections_init_blobs.S")
if(EXISTS "${DATA_INIT_FILE}")
    list(APPEND MKW_GAME_DATA_SOURCES "${DATA_INIT_FILE}")
endif()
# Crash-report symbolization table emitted by generate-data-init. The stub
# (deliberately outside the globbed src/ tree so it is never picked up twice)
# keeps link succeeding when the generated table has not been produced yet.
set(GUEST_SYMBOL_TABLE_FILE "${MKW_RUNTIME_SOURCE_DIR}/../generated/guest_symbol_table.cpp")
if(EXISTS "${GUEST_SYMBOL_TABLE_FILE}")
    list(APPEND MKW_GAME_DATA_SOURCES "${GUEST_SYMBOL_TABLE_FILE}")
else()
    list(APPEND MKW_GAME_DATA_SOURCES "${MKW_RUNTIME_SOURCE_DIR}/cmake/guest_symbol_table_stub.cpp")
endif()
if(EXISTS "${DATA_INIT_BLOB_ASM}")
    enable_language(ASM)
    set_source_files_properties("${DATA_INIT_BLOB_ASM}" PROPERTIES LANGUAGE ASM SKIP_UNITY_BUILD_INCLUSION ON)
    list(APPEND MKW_GAME_DATA_SOURCES "${DATA_INIT_BLOB_ASM}")
endif()
# Runtime glue that depends on generated/ headers (e.g. RuntimeConfig.h).
file(GLOB MKW_GAME_GLUE_SOURCES CONFIGURE_DEPENDS "${MKW_RUNTIME_SOURCE_DIR}/game/*.cpp")
list(APPEND MKW_GAME_DATA_SOURCES ${MKW_GAME_GLUE_SOURCES})

if(MKW_PLATFORM_MACOS)
    find_library(MKW_IOKIT_FRAMEWORK IOKit REQUIRED)
    find_library(MKW_COREFOUNDATION_FRAMEWORK CoreFoundation REQUIRED)
endif()

set(MKW_RUNTIME_CONFIG "${MKW_RUNTIME_SOURCE_DIR}/../generated/RuntimeConfig.h")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${MKW_RUNTIME_CONFIG}")
file(READ "${MKW_RUNTIME_CONFIG}" _runtime_config)
if(NOT _runtime_config MATCHES "GAME_ID\\[\\] = \"([A-Za-z0-9]+)\"")
    message(FATAL_ERROR "${MKW_RUNTIME_CONFIG} has no game id; run the translator first")
endif()
set(MKW_GAME_ID "${CMAKE_MATCH_1}")
include("${CMAKE_CURRENT_LIST_DIR}/TranslatedPgo.cmake")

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

# Translated shard TUs are the memory-hungry compiles; everything else in the build is
# comparatively small. A dedicated Ninja job pool caps how many of them run at once so the
# global parallelism can use every core for the cheap TUs without the memory ceiling being a
# guess. The pool depth is per-machine (derived from installed RAM by LocalBuild.ps1) and is
# deliberately not part of the canonical flag set: it changes scheduling, never output bytes.
if(MKW_TRANSLATED_COMPILE_JOBS GREATER 0)
    set_property(GLOBAL APPEND PROPERTY JOB_POOLS "mkw_translated=${MKW_TRANSLATED_COMPILE_JOBS}")
endif()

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

function(mkw_bound_translated_compiles target)
    if(MKW_TRANSLATED_COMPILE_JOBS GREATER 0)
        set_property(TARGET ${target} PROPERTY JOB_POOL_COMPILE mkw_translated)
    endif()
endfunction()

function(mkw_configure_translated_target target)
    mkw_configure_object_target(${target})
    target_compile_features(${target} PRIVATE cxx_std_20)
    target_compile_definitions(${target} PRIVATE MKW_TRANSLATED_CODE=1)
    mkw_apply_translated_compile_options(${target})
    mkw_bound_translated_compiles(${target})
endfunction()

# the game being built may have its own folder of runtime sources
string(SUBSTRING "${MKW_GAME_ID}" 0 3 MKW_GAME_FOLDER)
file(GLOB_RECURSE MKW_GAME_SOURCES CONFIGURE_DEPENDS "${MKW_RUNTIME_SOURCE_DIR}/src/games/${MKW_GAME_FOLDER}/*.cpp")

mkw_select_runtime_provider()
if(MKW_RUNTIME_USE_PREBUILT)
    set(MKW_RUNTIME_PREBUILT_TARGETS mkw_runtime_prebuilt)
    mkw_import_prebuilt_runtime(mkw_runtime_prebuilt "${MKW_NP_RUNTIME_ARCHIVE_PATH}")
    if(MKW_GAME_SOURCES)
        string(REGEX REPLACE "(\\.[a-z]+)$" "_${MKW_GAME_FOLDER}\\1" _game_archive "${MKW_NP_RUNTIME_ARCHIVE_PATH}")
        mkw_import_prebuilt_runtime(mkw_game_runtime_prebuilt "${_game_archive}")
        list(APPEND MKW_RUNTIME_PREBUILT_TARGETS mkw_game_runtime_prebuilt)
    endif()
    # A replacement archive can carry an older mtime than the last link, so relink on fingerprint change.
    set(MKW_RUNTIME_PREBUILT_STAMP "${CMAKE_BINARY_DIR}/mkw_runtime_prebuilt.stamp")
    file(CONFIGURE OUTPUT "${MKW_RUNTIME_PREBUILT_STAMP}" CONTENT "${MKW_NP_RUNTIME_FINGERPRINT}\n")
else()
    mkw_add_runtime_library(mkw_runtime_common OBJECT ${SOURCES} ${MKW_GAME_SOURCES})
endif()

add_library(mkw_game_data OBJECT ${MKW_GAME_DATA_SOURCES})
mkw_configure_object_target(mkw_game_data)
target_compile_features(mkw_game_data PRIVATE cxx_std_20)
target_compile_definitions(mkw_game_data PRIVATE
    SDL_MAIN_HANDLED
    _DISABLE_STRING_ANNOTATION _DISABLE_VECTOR_ANNOTATION)
if(MKW_SETUP_VERSION)
    set_property(SOURCE "${MKW_RUNTIME_SOURCE_DIR}/game/setup_version.cpp" APPEND PROPERTY
        COMPILE_DEFINITIONS "MKW_SETUP_VERSION=\"${MKW_SETUP_VERSION}\"")
endif()
mkw_runtime_link_dependencies(mkw_game_data PRIVATE)
set_target_properties(mkw_game_data PROPERTIES UNITY_BUILD OFF)
mkw_apply_common_compile_options(mkw_game_data)

# Host ISA guard deliberately keeps the plain baseline ISA and checks the
# selected x86 profile before optional instructions can execute. AArch64 has
# no equivalent optional ISA floor to probe: NEON/FMA are architectural
# requirements.
if(MKW_HOST_IS_X86_64)
    add_library(mkw_cpu_baseline OBJECT "${MKW_CPU_BASELINE_SOURCE}")
    target_compile_features(mkw_cpu_baseline PRIVATE cxx_std_17)
    set_target_properties(mkw_cpu_baseline PROPERTIES UNITY_BUILD OFF)
    target_compile_options(mkw_cpu_baseline PRIVATE -w)
    if(MKW_HOST_GUARD_X86_PROFILE STREQUAL "v2")
        target_compile_definitions(mkw_cpu_baseline PRIVATE MKW_X86_CPU_PROFILE_V2=1)
    elseif(MKW_HOST_GUARD_X86_PROFILE STREQUAL "v4")
        target_compile_definitions(mkw_cpu_baseline PRIVATE MKW_X86_CPU_PROFILE_V4=1)
    endif()
endif()

if(NOT MKW_BASE_COMMON_SHARDS)
    message(FATAL_ERROR "Translator build graph contains no shared base shards")
endif()

# Translated code compiles against the guest ABI surface only, so runtime
# implementation edits do not invalidate its PCH.
set(MKW_TRANSLATED_PCH "${MKW_RUNTIME_SOURCE_DIR}/include/guest_abi/guest_abi_pch.h")
if(NOT EXISTS "${MKW_TRANSLATED_PCH}")
    set(MKW_TRANSLATED_PCH "${MKW_RUNTIME_SOURCE_DIR}/include/mkw_pch.h")
endif()

add_library(mkw_base_shared STATIC ${MKW_BASE_COMMON_SHARDS})
mkw_configure_translated_target(mkw_base_shared)
target_precompile_headers(mkw_base_shared PRIVATE "${MKW_TRANSLATED_PCH}")

# Registration and indirect-dispatch tables are translator output too; they
# compile with the translated configuration rather than inside the products.
add_library(mkw_base_registration OBJECT ${MKW_BASE_REGISTRATION_SOURCES})
mkw_configure_translated_target(mkw_base_registration)
target_precompile_headers(mkw_base_registration REUSE_FROM mkw_base_shared)

if(MKW_BASE_PORTABLE_SENSITIVE_SHARDS)
    add_library(mkw_base_sensitive OBJECT ${MKW_BASE_PORTABLE_SENSITIVE_SHARDS})
    mkw_configure_translated_target(mkw_base_sensitive)
    target_precompile_headers(mkw_base_sensitive REUSE_FROM mkw_base_shared)
endif()

if(MKW_HAVE_RETRO_REWIND)
    if(MKW_RETRO_PORTABLE_SENSITIVE_SHARDS)
        add_library(mkw_retro_sensitive OBJECT ${MKW_RETRO_PORTABLE_SENSITIVE_SHARDS})
        mkw_configure_translated_target(mkw_retro_sensitive)
        target_precompile_headers(mkw_retro_sensitive REUSE_FROM mkw_base_shared)
    endif()

    set(MKW_RETRO_TRANSLATED_SOURCES ${MKW_RETRO_MOD_SHARDS} ${MKW_RETRO_EXTRA_SOURCES})
    set(MKW_RETRO_BLOB_OBJECTS)
    foreach(source IN LISTS MKW_RETRO_EXTRA_SOURCES)
        if(source MATCHES "\\.S$")
            enable_language(ASM)
            set_source_files_properties("${source}" PROPERTIES LANGUAGE ASM SKIP_PRECOMPILE_HEADERS ON)
        endif()
    endforeach()
    # mod_data_patches (MKW_RETRO_EXTRA_SOURCES) calls runtime APIs directly; it
    # keeps the full runtime include path this target already has.
    add_library(mkw_retro_rewind_functions OBJECT ${MKW_RETRO_TRANSLATED_SOURCES})
    mkw_configure_translated_target(mkw_retro_rewind_functions)
    target_precompile_headers(mkw_retro_rewind_functions REUSE_FROM mkw_base_shared)

    add_library(mkw_retro_registration OBJECT ${MKW_RETRO_REGISTRATION_SOURCES})
    mkw_configure_translated_target(mkw_retro_registration)
    target_precompile_headers(mkw_retro_registration REUSE_FROM mkw_base_shared)
endif()

function(mkw_configure_product target)
    if(TARGET mkw_runtime_common)
        target_sources(${target} PRIVATE $<TARGET_OBJECTS:mkw_runtime_common>)
    else()
        # Natives self-register from static constructors, so every archive
        # member must be kept. Listed before mkw_base_shared so single-pass
        # linkers resolve the runtime's references to translated functions.
        target_link_libraries(${target} PRIVATE "$<LINK_LIBRARY:WHOLE_ARCHIVE,${MKW_RUNTIME_PREBUILT_TARGETS}>")
        set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS "${MKW_RUNTIME_PREBUILT_STAMP}")
    endif()
    target_sources(${target} PRIVATE $<TARGET_OBJECTS:mkw_game_data>)
    if(MKW_TRANSLATED_PGO_GENERATE)
        set(_dumper "${MKW_RUNTIME_SOURCE_DIR}/cmake/translated_pgo_dumper.cpp")
        target_sources(${target} PRIVATE "${_dumper}")
        set_source_files_properties("${_dumper}" PROPERTIES SKIP_PRECOMPILE_HEADERS ON SKIP_UNITY_BUILD_INCLUSION ON)
        target_link_options(${target} PRIVATE -fprofile-generate)
    elseif(MKW_TRANSLATED_PGO_ORDER)
        target_link_options(${target} PRIVATE
            "LINKER:--Xlink=/ignore:4037" "LINKER:--Xlink=/order:@${MKW_TRANSLATED_PGO_ORDER}")
        set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS "${MKW_TRANSLATED_PGO_ORDER}")
    endif()
    # Startup CPU check. Must stay a separate object library so it keeps the
    # plain baseline ISA while everything around it is built for x86-64-v3.
    if(MKW_HOST_IS_X86_64)
        target_sources(${target} PRIVATE $<TARGET_OBJECTS:mkw_cpu_baseline>)
    endif()
    target_include_directories(${target} PRIVATE
        "${MKW_RUNTIME_SOURCE_DIR}/include"
        "${MKW_RUNTIME_SOURCE_DIR}/src"
        # Workspace root, so translator output is spelled "generated/<x>.h"
        # instead of a ../ chain whose depth depends on the includer.
        "${MKW_RUNTIME_SOURCE_DIR}/.."
        "${MKW_AURORA_DIR}/include")
    target_compile_definitions(${target} PRIVATE
        SDL_MAIN_HANDLED _DISABLE_STRING_ANNOTATION _DISABLE_VECTOR_ANNOTATION TARGET_PC)
    target_compile_features(${target} PRIVATE cxx_std_20)
    mkw_apply_common_compile_options(${target})
    target_link_libraries(${target} PRIVATE
        mkw_platform mkw_base_shared mkw::pugixml mkw::toml11 mkw::cryptopp mkw::mbedtls)

    target_link_libraries(${target} PRIVATE
        aurora::gx aurora::pad aurora::si aurora::vi aurora::mtx)
    if(MKW_PLATFORM_WINDOWS)
        # A PDB of public symbols next to the executable lets crash logs name host frames in the runtime,
        # aurora and translated code. Nothing is compiled with -g, so the generated code is unchanged.
        target_link_options(${target} PRIVATE "LINKER:--pdb=")
    endif()
    if(MKW_PLATFORM_MACOS)
        target_link_libraries(${target} PRIVATE
            "${MKW_IOKIT_FRAMEWORK}" "${MKW_COREFOUNDATION_FRAMEWORK}" "${MKW_COREAUDIO_FRAMEWORK}")
        target_link_options(${target} PRIVATE
            "LINKER:-U,_OBJC_CLASS_$_MTLLogStateDescriptor")
    endif()
    if(EXISTS "${MKW_AURORA_DIR}/cmake/AuroraCopyRuntimeDLLs.cmake")
        include("${MKW_AURORA_DIR}/cmake/AuroraCopyRuntimeDLLs.cmake")
        aurora_copy_runtime_dlls(${target})
    endif()
    if(TARGET sqlite3)
        get_target_property(MKW_SQLITE_TARGET_TYPE sqlite3 TYPE)
    endif()
    if(TARGET sqlite3 AND
       (MKW_SQLITE_TARGET_TYPE STREQUAL "SHARED_LIBRARY" OR
        MKW_SQLITE_TARGET_TYPE STREQUAL "MODULE_LIBRARY"))
        add_custom_command(TARGET ${target} POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:sqlite3> $<TARGET_FILE_DIR:${target}> VERBATIM)
    endif()

    if(MKW_PLATFORM_WINDOWS)
        target_link_libraries(${target} PRIVATE
            dbghelp user32 winmm ws2_32 iphlpapi secur32 crypt32 windowsapp bthprops cfgmgr32)

        set_target_properties(${target} PROPERTIES WIN32_EXECUTABLE TRUE)
    elseif(MKW_PLATFORM_LINUX OR MKW_PLATFORM_MACOS_X86_64)
        # mkw_runtime_common is an OBJECT library: WiiCompiled/RetroRewind only pull in its .o
        # files via $<TARGET_OBJECTS:>, which does not propagate mkw_runtime_common's own
        # target_link_libraries (object libraries don't carry usage requirements to a consumer
        # that isn't itself linked against as a target). fiber_manager.cpp's co_* calls live in
        # those objects, so the actual executable link needs mkw::libco directly, same as it
        # needs it independently of that first `if(WIN32)` branch above. ${CMAKE_DL_LIBS} is
        # here for the same reason: music_attenuation.cpp's dlopen(libdbus-1) lives in those
        # objects (empty string on glibc >= 2.34, where dl* is in libc).
        target_link_libraries(${target} PRIVATE mkw::libco ${CMAKE_DL_LIBS})
    endif()
    if(MKW_PLATFORM_WINDOWS)
        # The runtime DLLs the product loads come from the x86_64 target sysroot beside the
        # compiler's bin directory (llvm-mingw/x86_64-w64-mingw32/bin), resolved from the compiler path
        # instead of spawning the compiler for each DLL and product. The host compiler's own bin
        # copies are deliberately never used: they belong to the compiler, not to the target.
        if(NOT DEFINED MKW_LLVM_MINGW_TARGET_BIN)
            get_filename_component(mkw_compiler_bin "${CMAKE_CXX_COMPILER}" DIRECTORY)
            get_filename_component(mkw_llvm_mingw_root "${mkw_compiler_bin}" DIRECTORY)
            set(MKW_LLVM_MINGW_TARGET_BIN "${mkw_llvm_mingw_root}/x86_64-w64-mingw32/bin")
        endif()
        foreach(runtime_dll libc++.dll libunwind.dll)
            set(runtime_dll_path "${MKW_LLVM_MINGW_TARGET_BIN}/${runtime_dll}")
            if(NOT EXISTS "${runtime_dll_path}")
                message(FATAL_ERROR
                    "llvm-mingw x86_64 target runtime DLL not found: ${runtime_dll_path}")
            endif()
            add_custom_command(TARGET ${target} POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${runtime_dll_path}" $<TARGET_FILE_DIR:${target}> VERBATIM)
        endforeach()
    endif()

    add_custom_command(TARGET ${target} POST_BUILD COMMAND ${CMAKE_COMMAND} -E touch
        "$<TARGET_FILE_DIR:${target}>/wiimote-service-v1" VERBATIM)

    set(MKW_WII_BOOTSTRAP_SOURCE_DIR "${MKW_RUNTIME_SOURCE_DIR}/assets/wii")
    if(NOT EXISTS "${MKW_WII_BOOTSTRAP_SOURCE_DIR}/shared2/wc24")
        message(FATAL_ERROR "Missing Wii first-run bootstrap payload: ${MKW_WII_BOOTSTRAP_SOURCE_DIR}")
    endif()
    add_custom_command(TARGET ${target} POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${MKW_WII_BOOTSTRAP_SOURCE_DIR}" "$<TARGET_FILE_DIR:${target}>/wii_bootstrap" VERBATIM)

    set(MKW_DSP_COEFFICIENT_ROM "${MKW_RUNTIME_SOURCE_DIR}/assets/dsp/dsp_coef.bin")
    if(NOT EXISTS "${MKW_DSP_COEFFICIENT_ROM}")
        message(FATAL_ERROR "Missing Wii DSP coefficient ROM: ${MKW_DSP_COEFFICIENT_ROM}")
    endif()
    file(SHA256 "${MKW_DSP_COEFFICIENT_ROM}" MKW_DSP_COEFFICIENT_ROM_SHA256)
    if(NOT MKW_DSP_COEFFICIENT_ROM_SHA256 STREQUAL
       "d7741279c2e8ec5c5fb318f8fbdd6de6bf583520d288e836a5383233a4238179")
        message(FATAL_ERROR "Wii DSP coefficient ROM hash mismatch: ${MKW_DSP_COEFFICIENT_ROM_SHA256}")
    endif()
    add_custom_command(TARGET ${target} POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${MKW_DSP_COEFFICIENT_ROM}" "$<TARGET_FILE_DIR:${target}>/dsp_coef.bin" VERBATIM)

    # Aurora imports this portable recipe database into each user's writable
    # pipeline cache. Keep the upstream filename so its default resourcesPath
    # lookup works without application-specific configuration.
    # the recipes are Mario Kart Wii's, other games would only compile them for nothing
    if(NOT MKW_GAME_FOLDER STREQUAL "RMC")
        add_custom_command(TARGET ${target} POST_BUILD COMMAND ${CMAKE_COMMAND} -E rm -f
            "$<TARGET_FILE_DIR:${target}>/initial_pipeline_cache.db" VERBATIM)
    else()
        set(MKW_INITIAL_PIPELINE_CACHE
            "${MKW_RUNTIME_SOURCE_DIR}/assets/pipeline/initial_pipeline_cache.db")
        if(NOT EXISTS "${MKW_INITIAL_PIPELINE_CACHE}")
            message(FATAL_ERROR "Missing transferable Aurora pipeline cache: ${MKW_INITIAL_PIPELINE_CACHE}")
        endif()
        add_custom_command(TARGET ${target} POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${MKW_INITIAL_PIPELINE_CACHE}"
            "$<TARGET_FILE_DIR:${target}>/initial_pipeline_cache.db" VERBATIM)
    endif()

    # Non-Windows TLS (runtime/src/hle/net/network_ssl.cpp's mbed TLS path) needs a trusted root
    # CA bundle to verify server certificates against - Windows gets this for free from the OS via
    # Schannel, mbed TLS does not ship one itself. Not SHA256-pinned like the DSP ROM above: unlike
    # a fixed hardware ROM, this bundle is expected to be refreshed periodically as CAs rotate.
    # Windows gets its trust store from Schannel, so only the platforms that actually build the
    # mbed TLS path need the bundle beside the executable.
    if(NOT MKW_PLATFORM_WINDOWS)
        set(MKW_CA_CERTIFICATE_BUNDLE "${MKW_RUNTIME_SOURCE_DIR}/assets/certs/cacert.pem")
        if(NOT EXISTS "${MKW_CA_CERTIFICATE_BUNDLE}")
            message(FATAL_ERROR "Missing TLS root CA bundle: ${MKW_CA_CERTIFICATE_BUNDLE}")
        endif()
        add_custom_command(TARGET ${target} POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${MKW_CA_CERTIFICATE_BUNDLE}" "$<TARGET_FILE_DIR:${target}>/cacert.pem" VERBATIM)
    endif()
endfunction()

if(MKW_PLATFORM_WINDOWS)
    enable_language(RC)
endif()

# Own object library so the products' C++ options never reach the resource compiler.
function(mkw_add_product_icon target)
    if(MKW_PLATFORM_WINDOWS)
        add_library(${target}_icon OBJECT "${MKW_RUNTIME_SOURCE_DIR}/resources/${target}.rc")
        target_sources(${target} PRIVATE $<TARGET_OBJECTS:${target}_icon>)
    elseif(MKW_PLATFORM_LINUX)
        set(icon "${MKW_RUNTIME_SOURCE_DIR}/resources/${target}.png")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${icon}")
        file(READ "${icon}" png HEX)
        string(REGEX REPLACE "(..)" "0x\\1," icon_bytes "${png}")
        configure_file("${MKW_RUNTIME_SOURCE_DIR}/resources/linux_icon.cpp.in"
            "${CMAKE_CURRENT_BINARY_DIR}/${target}_icon.cpp" @ONLY)
        target_sources(${target} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/${target}_icon.cpp")
    endif()
endfunction()

add_executable(WiiCompiled "${MKW_BASE_PRODUCT_SOURCE}")
mkw_configure_product(WiiCompiled)
mkw_add_product_icon(WiiCompiled)
target_sources(WiiCompiled PRIVATE $<TARGET_OBJECTS:mkw_base_registration>)
target_precompile_headers(WiiCompiled PRIVATE
    "${MKW_RUNTIME_SOURCE_DIR}/include/mkw_pch.h")
if(TARGET mkw_base_sensitive)
    target_sources(WiiCompiled PRIVATE $<TARGET_OBJECTS:mkw_base_sensitive>)
endif()

if(MKW_HAVE_RETRO_REWIND)
    add_executable(RetroRewind "${MKW_RETRO_REWIND_PRODUCT_SOURCE}")
    mkw_configure_product(RetroRewind)
    mkw_add_product_icon(RetroRewind)
    target_precompile_headers(RetroRewind REUSE_FROM WiiCompiled)
    target_sources(RetroRewind PRIVATE $<TARGET_OBJECTS:mkw_retro_registration>)
    if(TARGET mkw_retro_sensitive)
        target_sources(RetroRewind PRIVATE $<TARGET_OBJECTS:mkw_retro_sensitive>)
    endif()
    target_sources(RetroRewind PRIVATE $<TARGET_OBJECTS:mkw_retro_rewind_functions>)
    if(MKW_RETRO_BLOB_OBJECTS)
        target_sources(RetroRewind PRIVATE ${MKW_RETRO_BLOB_OBJECTS})
    endif()
    add_custom_target(mkw_release DEPENDS WiiCompiled RetroRewind)
else()
    add_custom_target(mkw_release DEPENDS WiiCompiled)
    message(STATUS "RetroRewind target disabled (run translate-mod and emit-build-shards)")
endif()

# mkw_runtime_common gets the same flags from mkw_add_runtime_library.
set(MKW_ALL_BUILD_TARGETS
    mkw_game_data mkw_base_shared mkw_base_registration mkw_base_sensitive mkw_retro_sensitive
    mkw_retro_rewind_functions mkw_retro_registration WiiCompiled RetroRewind)
set(MKW_TRANSLATED_BUILD_TARGETS
    mkw_base_shared mkw_base_registration mkw_base_sensitive mkw_retro_sensitive
    mkw_retro_rewind_functions mkw_retro_registration)
foreach(target IN LISTS MKW_ALL_BUILD_TARGETS)
    if(TARGET ${target})
        if(target IN_LIST MKW_TRANSLATED_BUILD_TARGETS)
            mkw_apply_translated_arch(${target})
        else()
            mkw_apply_baseline_arch(${target})
        endif()
    endif()
endforeach()
