# Wii U product: the runtime, the translated game and Aurora on GX2 in one .rpx.
#
# Included by runtime/CMakeLists.txt in place of PublicProducts.cmake when building for
# Cafe OS with MKW_BUILD_PRODUCTS. The desktop products' toolchain-specific pieces (Clang
# options, precompiled headers, SDL, Dawn, Windows resources) do not apply; the rest
# follows the same graph: translated shards, registration tables, game data, runtime.
#
# The output carries the game's code and data, translated from the user's own copy: like
# the desktop products it is built locally and never distributed.

set(MKW_TRANSLATED_SHARD_MANIFEST
    "${CMAKE_CURRENT_LIST_DIR}/../../generated/build_shards/shards.cmake"
    CACHE FILEPATH "Translator-owned aggregate shard manifest")
if(NOT EXISTS "${MKW_TRANSLATED_SHARD_MANIFEST}")
    message(FATAL_ERROR
        "Missing translator-owned shard manifest: ${MKW_TRANSLATED_SHARD_MANIFEST}. "
        "Run Translator.Cli emit-build-shards first; see translator/README.md.")
endif()
include("${MKW_TRANSLATED_SHARD_MANIFEST}")

set(_mkw_src "${MKW_RUNTIME_SOURCE_DIR}/src")
set(_mkw_generated "${MKW_RUNTIME_SOURCE_DIR}/../generated")

# Runtime sources built on SDL3's audio, HID and keyboard parts, Dear ImGui or mbed TLS,
# none of which exist on Cafe OS. src/platform/wiiu/ provides what the rest of the runtime
# needs from them. Gamepad input stays: the Wii U platform layer implements Aurora's PAD API
# and the few SDL gamepad calls over the GamePad and Pro Controllers.
set(MKW_WIIU_REPLACED_SOURCES
    audio_backend.cpp
    controller_mapping_wizard.cpp
    friend_code_keyboard.cpp
    hle/net/network_ssl.cpp
    settings_overlay.cpp
    wiimote/wiimote_host.cpp
    wiimote/wiimote_platform_unix.cpp
    wiimote/wiimote_platform_windows.cpp
)
set(MKW_WIIU_RUNTIME_SOURCES ${SOURCES})
foreach(_source IN LISTS MKW_WIIU_REPLACED_SOURCES)
    list(REMOVE_ITEM MKW_WIIU_RUNTIME_SOURCES "${_mkw_src}/${_source}")
endforeach()

set(MKW_WIIU_INCLUDES
    "${MKW_RUNTIME_SOURCE_DIR}/include"
    "${_mkw_src}"
    "${MKW_RUNTIME_SOURCE_DIR}/.."
    ${MKW_AURORA_WIIU_INCLUDES})
set(MKW_WIIU_DEFINITIONS
    TARGET_PC SDL_MAIN_HANDLED
    MKW_TRANSLATED_GUEST_REGION=${MKW_TRANSLATED_GUEST_REGION}
    ${MKW_AURORA_WIIU_DEFINITIONS})

function(mkw_wiiu_configure target)
    target_include_directories(${target} PRIVATE ${MKW_WIIU_INCLUDES})
    target_compile_definitions(${target} PRIVATE ${MKW_WIIU_DEFINITIONS})
    target_compile_features(${target} PRIVATE cxx_std_23)
    set_target_properties(${target} PROPERTIES UNITY_BUILD OFF)
endfunction()

# Translated code: 72 shards of a few MB each. -O2 like the desktop build; warnings off,
# the code is generated.
add_library(mkw_wiiu_translated STATIC ${MKW_BASE_COMMON_SHARDS})
mkw_wiiu_configure(mkw_wiiu_translated)
target_compile_options(mkw_wiiu_translated PRIVATE -O2 -w)

add_library(mkw_wiiu_registration OBJECT ${MKW_BASE_REGISTRATION_SOURCES})
mkw_wiiu_configure(mkw_wiiu_registration)
target_compile_options(mkw_wiiu_registration PRIVATE -O2 -w)

# Game data: the DOL/REL sections the translator embeds. Its blob file is written for
# PE/COFF (.rdata); the ELF copy below only renames the section.
set(_mkw_blob_asm "${_mkw_generated}/data_sections_init_blobs.S")
set(_mkw_blob_asm_elf "${CMAKE_BINARY_DIR}/data_sections_init_blobs_elf.S")
file(READ "${_mkw_blob_asm}" _mkw_blob_text)
string(REPLACE ".section .rdata,\"dr\"" ".section .rodata.mkw_game_data,\"a\"" _mkw_blob_text "${_mkw_blob_text}")
file(CONFIGURE OUTPUT "${_mkw_blob_asm_elf}" CONTENT "${_mkw_blob_text}" @ONLY)
enable_language(ASM)
set_source_files_properties("${_mkw_blob_asm_elf}" PROPERTIES LANGUAGE ASM)
file(GLOB _mkw_game_glue CONFIGURE_DEPENDS "${MKW_RUNTIME_SOURCE_DIR}/game/*.cpp")
add_library(mkw_wiiu_game_data OBJECT
    "${_mkw_generated}/data_sections_init.cpp"
    "${_mkw_generated}/guest_symbol_table.cpp"
    "${_mkw_blob_asm_elf}"
    ${_mkw_game_glue})
mkw_wiiu_configure(mkw_wiiu_game_data)
target_compile_options(mkw_wiiu_game_data PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-O2 -w>)

# 64-bit atomics: devkitPPC ships no libatomic (see the file).
add_library(mkw_wiiu_runtime OBJECT ${MKW_WIIU_RUNTIME_SOURCES}
    "${_mkw_src}/platform/wiiu/atomic64_wiiu.c")
mkw_wiiu_configure(mkw_wiiu_runtime)
target_compile_options(mkw_wiiu_runtime PRIVATE -O2)
target_link_libraries(mkw_wiiu_runtime PRIVATE
    mkw_platform mkw::pugixml mkw::toml11 mkw::cryptopp mkw::libco)

add_executable(WiiCompiled
    "${MKW_BASE_PRODUCT_SOURCE}"
    $<TARGET_OBJECTS:mkw_wiiu_registration>
    $<TARGET_OBJECTS:mkw_wiiu_game_data>
    $<TARGET_OBJECTS:mkw_wiiu_runtime>
    $<TARGET_OBJECTS:aurora_wiiu_gx>
    $<TARGET_OBJECTS:aurora_wiiu_backend>)
mkw_wiiu_configure(WiiCompiled)
target_compile_options(WiiCompiled PRIVATE -O2)
target_link_libraries(WiiCompiled PRIVATE
    mkw_wiiu_translated mkw_platform mkw::pugixml mkw::toml11 mkw::cryptopp mkw::libco
    ${MKW_AURORA_WIIU_LIBRARIES})
# Condition variables; see src/platform/wiiu/cond_wait_wiiu.cpp.
target_link_options(WiiCompiled PRIVATE
    -Wl,--wrap=__syscall_cond_wait -Wl,--wrap=__syscall_cond_wait_recursive
    -Wl,--wrap=__syscall_cond_signal -Wl,--wrap=__syscall_cond_broadcast -Wl,--wrap=__syscall_cond_close
    # Thread placement; see RuntimePlatform::ThreadPlacementScope in src/platform/host_platform.cpp.
    -Wl,--wrap=OSCreateThread)
mkw_wiiu_create_rpx(WiiCompiled)
# The .wuhb gets a title ID from its metadata rather than from the file contents, so Cemu
# keeps one shader cache across builds (a bare .rpx starts a new one every build), and on
# the console it shows up on the Wii U Menu and exits back to it.
mkw_wiiu_create_wuhb(WiiCompiled
    NAME "Wiicompiled"
    SHORT_NAME "Wiicompiled"
    AUTHOR "Wiicompiled")
