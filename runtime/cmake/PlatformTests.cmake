get_filename_component(MKW_TEST_RUNTIME_DIR "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)

# host tests use the same symbol definitions as a translated game, without needing a dol
function(mkw_test_guest_symbols output)
    set(names)
    set(map "${MKW_TEST_RUNTIME_DIR}/../projects/mkwii/MAP.txt")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${map}")
    foreach(source IN ITEMS
            include/guest_abi/dispatch.h include/guest_abi/native_cpu_calls.inc
            src/fiber_manager.cpp src/system_bridge.cpp src/hle/gx/gx_internal.h src/hle/gx/gx_interrupts.cpp
            src/hle/os/os_internal.h src/hle/os/os_scheduler.cpp src/hle/os/os_thread.cpp
            src/hle/net/network_deferred.cpp tests/system_bridge_tests.cpp)
        set(path "${MKW_TEST_RUNTIME_DIR}/${source}")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${path}")
        file(READ "${path}" contents)
        string(REGEX MATCHALL "(GUEST_(ADDRESS|FUNC|NEXT)|MKW_KNOWN_[A-Z0-9_]+)\\([A-Za-z0-9_:]+" refs "${contents}")
        list(TRANSFORM refs REPLACE "^.*\\(" "")
        list(APPEND names ${refs})
    endforeach()
    list(REMOVE_DUPLICATES names)
    list(JOIN names "|" pattern)
    file(STRINGS "${map}" entries REGEX "^[0-9a-fA-F]+[ \t]+(${pattern})$")
    list(TRANSFORM entries REPLACE "^([0-9a-fA-F]+)[ \t]+(.+)$" "GUEST_SYMBOL(\\2, 0x\\1u)")
    list(APPEND entries "GUEST_SYMBOL(Test::Missing, 0xF0000000u)")
    list(JOIN entries "\n" symbols)
    file(CONFIGURE OUTPUT "${output}" CONTENT "${symbols}\n" @ONLY)
endfunction()

set(MKW_TEST_GAME_DIR "${CMAKE_CURRENT_BINARY_DIR}/test_game")
mkw_test_guest_symbols("${MKW_TEST_GAME_DIR}/generated/guest_symbols.inc")
mkw_test_guest_symbols("${MKW_TEST_GAME_DIR}/generated/guest_symbols_translated.inc")
add_library(mkw_test_game STATIC
    "${MKW_TEST_RUNTIME_DIR}/tests/guest_symbols.cpp"
    "${MKW_TEST_RUNTIME_DIR}/tests/test_symbols.cpp"
    "${MKW_TEST_RUNTIME_DIR}/tests/test_game.cpp")
target_include_directories(mkw_test_game PRIVATE "${MKW_TEST_RUNTIME_DIR}/include" PUBLIC "${MKW_TEST_GAME_DIR}")
target_compile_features(mkw_test_game PUBLIC cxx_std_20)

# Keep these independent from Aurora's BUILD_TESTING option: they validate the
# project's host-platform contracts, not Aurora's third-party test suite.
enable_testing()

find_package(Threads REQUIRED)

if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(AMD64|amd64|x86_64|X86_64)$")
    set(MKW_TEST_X86 TRUE)
    set(MKW_TEST_CPU_FLAGS -march=x86-64-${MKW_X86_CPU_PROFILE})
endif()
if(NOT CMAKE_CROSSCOMPILING OR CMAKE_CROSSCOMPILING_EMULATOR)
    set(MKW_TEST_CAN_RUN TRUE)
endif()
if(MKW_PLATFORM_WINDOWS)
    set(MKW_TEST_REGISTRY_LIBRARY advapi32)
    set(MKW_TEST_SOCKET_LIBRARY ws2_32)
endif()
# the float model of translated code.
set(MKW_TEST_STRICT_FLOAT -fno-fast-math -ffp-contract=off)

# Builds one test program, as C++20 unless STD says otherwise. SOURCES and INCLUDES may be relative
# to the runtime directory, and INCLUDES are searched before include/.
function(mkw_add_test_program target)
    cmake_parse_arguments(PARSE_ARGV 1 arg "" "STD" "SOURCES;INCLUDES;LIBRARIES;DEFINITIONS;OPTIONS")
    if(NOT arg_STD)
        set(arg_STD 20)
    endif()
    list(APPEND arg_INCLUDES include)
    list(TRANSFORM arg_SOURCES PREPEND "${MKW_TEST_RUNTIME_DIR}/" REGEX "^(tests|src)/")
    list(TRANSFORM arg_INCLUDES PREPEND "${MKW_TEST_RUNTIME_DIR}/" REGEX "^(tests/|src|include|third_party)")
    add_executable(${target} ${arg_SOURCES})
    target_include_directories(${target} BEFORE PRIVATE ${arg_INCLUDES})
    target_compile_features(${target} PRIVATE cxx_std_${arg_STD})
    target_compile_definitions(${target} PRIVATE ${arg_DEFINITIONS})
    target_compile_options(${target} PRIVATE ${arg_OPTIONS})
    target_link_libraries(${target} PRIVATE ${arg_LIBRARIES})
    set_target_properties(${target} PROPERTIES UNITY_BUILD OFF)
endfunction()

# The same, and runs it without arguments.
function(mkw_add_test target)
    mkw_add_test_program(${target} ${ARGN})
    add_test(NAME ${target} COMMAND ${target})
endfunction()

mkw_add_test(mkw_netplay_input_tests SOURCES
    tests/netplay_input_tests.cpp
    src/netplay_input.cpp
    src/wiimote/virtual_remote.cpp
    src/wiimote/wiimote_ext_crypto.cpp)
mkw_add_test(mkw_netplay_clock_tests SOURCES tests/netplay_clock_tests.cpp)

mkw_add_test(mkw_netplay_session_tests
    SOURCES tests/netplay_session_tests.cpp src/netplay_session.cpp
    INCLUDES tests/netplay_session_support
    LIBRARIES Threads::Threads ${MKW_TEST_SOCKET_LIBRARY})
if(MKW_PLATFORM_WINDOWS)
    target_compile_definitions(mkw_netplay_session_tests PRIVATE NOMINMAX)
endif()
set_tests_properties(mkw_netplay_session_tests PROPERTIES TIMEOUT 30)

# the tests-only build has no crypto++
if(TARGET mkw::cryptopp)
    mkw_add_test(mkw_mod_files_tests
        SOURCES tests/mod_files_tests.cpp src/hle/storage/pack_files.cpp
        LIBRARIES mkw::cryptopp)
endif()

if(MKW_BUILD_PSQ_TESTS)
    foreach(test IN ITEMS psq_helpers_tests psq_gqr_state_free_tests)
        mkw_add_test(mkw_${test} STD 17
            SOURCES tests/${test}.cpp src/ppc_quantized.cpp
            INCLUDES tests/psq_memory include/isa
            OPTIONS -O2 ${MKW_TEST_STRICT_FLOAT} -fno-slp-vectorize ${MKW_TEST_CPU_FLAGS})
    endforeach()
    add_test(NAME mkw_psq_reserved_tests COMMAND mkw_psq_helpers_tests reserved-type)
endif()

mkw_add_test(mkw_ppc_cr_logical_tests STD 17
    SOURCES tests/ppc_cr_logical_tests.cpp
    OPTIONS ${MKW_TEST_STRICT_FLOAT} ${MKW_TEST_CPU_FLAGS})
mkw_add_test(mkw_platform_paths_tests STD 17 SOURCES tests/platform_paths_tests.cpp LIBRARIES mkw_platform)
mkw_add_test(mkw_controller_mapping_rules_tests STD 17 SOURCES tests/controller_mapping_rules_tests.cpp)
mkw_add_test(mkw_discord_presence_protocol_tests STD 17 SOURCES tests/discord_presence_protocol_tests.cpp)
mkw_add_test(mkw_controller_speakers_tests SOURCES tests/controller_speakers_tests.cpp)
foreach(test IN ITEMS runtime_config_tests runtime_config_io_tests)
    mkw_add_test(mkw_${test}
        SOURCES tests/${test}.cpp
        INCLUDES third_party/toml11
        LIBRARIES mkw_test_game Threads::Threads ${MKW_TEST_REGISTRY_LIBRARY})
endforeach()

if(MKW_PLATFORM_MACOS)
    set(MKW_MEMORY_TEST_MAPPING_SOURCE src/guest_flat_memory_macos.cpp)
else()
    set(MKW_MEMORY_TEST_MAPPING_SOURCE src/guest_flat_memory.cpp)
endif()
mkw_add_test(mkw_memory_access_tests
    SOURCES tests/memory_access_tests.cpp src/memory.cpp ${MKW_MEMORY_TEST_MAPPING_SOURCE}
    LIBRARIES Threads::Threads
    OPTIONS ${MKW_TEST_STRICT_FLOAT} ${MKW_TEST_CPU_FLAGS})
if(MKW_PLATFORM_WINDOWS)
    target_link_libraries(mkw_memory_access_tests PRIVATE dbghelp)
endif()
add_test(NAME mkw_memory_access_wrap_unmapped_tests COMMAND mkw_memory_access_tests wrap-unmapped)
add_test(NAME mkw_memory_access_null_guard_tests COMMAND mkw_memory_access_tests null-guard)
set_tests_properties(mkw_memory_access_tests mkw_memory_access_wrap_unmapped_tests mkw_memory_access_null_guard_tests
    PROPERTIES TIMEOUT 60)

mkw_add_test(mkw_nand_save_tests STD 17 SOURCES tests/nand_save_tests.cpp)
mkw_add_test(mkw_nand_commit_tests STD 17
    SOURCES tests/nand_commit_tests.cpp src/hle/storage/nand_commit.cpp
    LIBRARIES Threads::Threads)
mkw_add_test(mkw_nand_guest_path_tests STD 17 SOURCES tests/nand_guest_path_tests.cpp)
mkw_add_test(mkw_nand_settings_tests STD 17 SOURCES tests/nand_settings_tests.cpp LIBRARIES Threads::Threads)
mkw_add_test(mkw_sdio_slot_tests SOURCES tests/sdio_slot_tests.cpp INCLUDES src)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    mkw_add_test_program(mkw_linux_graphics_retry_tests STD 17 SOURCES tests/linux_graphics_retry_tests.cpp)
    add_test(NAME mkw_linux_graphics_retry_tests COMMAND mkw_linux_graphics_retry_tests --test)
    add_test(NAME mkw_linux_graphics_retry_abort COMMAND mkw_linux_graphics_retry_tests --abort)
    add_test(NAME mkw_linux_graphics_retry_failed_exec COMMAND mkw_linux_graphics_retry_tests --failed-exec)
    set_tests_properties(mkw_linux_graphics_retry_tests mkw_linux_graphics_retry_abort
                         mkw_linux_graphics_retry_failed_exec PROPERTIES TIMEOUT 10)
endif()

mkw_add_test(mkw_log_paths_tests STD 17 SOURCES tests/log_paths_tests.cpp)
mkw_add_test(mkw_host_file_tests STD 17
    SOURCES tests/host_file_tests.cpp
    LIBRARIES Threads::Threads ${MKW_TEST_REGISTRY_LIBRARY})
mkw_add_test(mkw_system_bridge_tests
    SOURCES tests/system_bridge_tests.cpp src/system_bridge.cpp
    INCLUDES tests/system_bridge_support third_party/toml11
    LIBRARIES mkw_test_game)

enable_language(ASM)
set(_data "${MKW_TEST_RUNTIME_DIR}/tests/game_data")
add_library(mkw_game_data_fixture OBJECT "${MKW_TEST_RUNTIME_DIR}/tests/game_data_support/game_data.S")
target_compile_definitions(mkw_game_data_fixture PRIVATE "MKW_SETUP_VERSION=\"1.2.3\""
    "MKW_GAME_DATA=\"${_data}/game_data.bin\"" "MKW_MOD_DATA=\"${_data}/mod_data.bin\"")
set_property(SOURCE "${MKW_TEST_RUNTIME_DIR}/tests/game_data_support/game_data.S" APPEND PROPERTY
    OBJECT_DEPENDS "${_data}/game_data.bin;${_data}/mod_data.bin")
foreach(test IN ITEMS mkw_game_data_tests mkw_game_data_without_prolog_tests)
    mkw_add_test(${test}
        SOURCES
            tests/game_data_tests.cpp
            src/game_data.cpp
            src/mod_data.cpp
            src/product/product.cpp
            $<TARGET_OBJECTS:mkw_game_data_fixture>
        INCLUDES tests/game_data_support)
endforeach()
target_compile_definitions(mkw_game_data_without_prolog_tests PRIVATE MKW_TEST_WITHOUT_PROLOG=1)

mkw_add_test(mkw_guest_printf_tests
    SOURCES tests/guest_printf_tests.cpp src/hle/c_stdio.cpp
    INCLUDES tests/os_link_support src)

mkw_add_test(mkw_disc_info_tests
    SOURCES tests/disc_info_tests.cpp src/disc_info.cpp
    INCLUDES tests/disc_info_support
    LIBRARIES mkw_test_game)
add_test(NAME mkw_disc_info_fallback_tests COMMAND mkw_disc_info_tests fallback)

mkw_add_test(mkw_os_link_tests
    SOURCES tests/os_link_tests.cpp src/hle/os/os_link.cpp
    INCLUDES tests/os_link_support)

mkw_add_test(mkw_os_hle_tests
    SOURCES tests/os_hle_tests.cpp src/abi_bridge.cpp
    INCLUDES src
    LIBRARIES mkw_test_game Threads::Threads)
add_test(NAME mkw_os_missing_symbols_tests COMMAND mkw_os_hle_tests)
set_tests_properties(mkw_os_missing_symbols_tests PROPERTIES ENVIRONMENT "MKW_TEST_MISSING_OS_SYMBOLS=1")

mkw_add_test_program(mkw_os_rom_font_tests
    SOURCES tests/os_rom_font_tests.cpp src/hle/os/os_rom_font.cpp
    INCLUDES tests/os_link_support third_party/toml11
    LIBRARIES mkw_platform mkw_test_game)
add_test(NAME mkw_os_rom_font_tests COMMAND mkw_os_rom_font_tests
    WORKING_DIRECTORY "${MKW_TEST_RUNTIME_DIR}/assets/wii")

if(MKW_PLATFORM_WINDOWS)
    mkw_add_test(mkw_host_file_recovery_tests STD 17
        SOURCES tests/host_file_recovery_tests.cpp
        LIBRARIES ${MKW_TEST_REGISTRY_LIBRARY})
    mkw_add_test(mkw_state_free_abi_tests
        SOURCES tests/state_free_abi_tests.cpp
        LIBRARIES mkw_test_game
        OPTIONS -O2 -mno-red-zone)
endif()

mkw_add_test(mkw_direct_indirect_dispatch_tests
    SOURCES tests/direct_indirect_dispatch_tests.cpp
    INCLUDES src
    LIBRARIES mkw_test_game)
mkw_add_test(mkw_fpr_guard_tests SOURCES tests/fpr_guard_tests.cpp LIBRARIES mkw_test_game)
foreach(test IN ITEMS mkw_indirect_dispatch_registry_tests mkw_indirect_dispatch_registry_crosscheck_tests)
    mkw_add_test(${test}
        SOURCES tests/indirect_dispatch_registry_tests.cpp src/abi_bridge.cpp
        INCLUDES src
        LIBRARIES mkw_test_game)
endforeach()
target_compile_definitions(mkw_indirect_dispatch_registry_crosscheck_tests PRIVATE MKW_INDIRECT_DISPATCH_CROSSCHECK)
add_test(NAME mkw_summary_overflow_stop_test COMMAND mkw_indirect_dispatch_registry_tests summary-overflow)

mkw_add_test(mkw_u8_archive_tests STD 17 SOURCES tests/u8_archive_tests.cpp)
mkw_add_test(mkw_dvd_contract_tests SOURCES tests/dvd_contract_tests.cpp)

mkw_add_test(mkw_thp_decode_tests
    SOURCES tests/thp_decode_tests.cpp src/hle/os/os_host_call.cpp src/abi_bridge.cpp
    INCLUDES src
    LIBRARIES mkw_test_game Threads::Threads)
add_test(NAME mkw_thp_missing_helper_tests COMMAND mkw_thp_decode_tests missing)
add_test(NAME mkw_thp_mod_helper_tests COMMAND mkw_thp_decode_tests mod)
set_tests_properties(mkw_thp_decode_tests mkw_thp_missing_helper_tests mkw_thp_mod_helper_tests
    PROPERTIES ENVIRONMENT "MKW_THP_HOST_DECODE=1" TIMEOUT 30)

if(TARGET SDL3::SDL3)
    mkw_add_test(mkw_pad_trigger_tests
        SOURCES tests/pad_trigger_tests.cpp
        INCLUDES tests/pad_trigger_support "${MKW_AURORA_DIR}/include"
        LIBRARIES SDL3::SDL3
        DEFINITIONS TARGET_PC=1 AURORA)
endif()

if(TARGET "${AURORA_SDL3_TARGET}")
    mkw_add_test(mkw_gx_interrupts_tests
        SOURCES tests/gx_interrupts_tests.cpp src/hle/gx/gx_interrupts.cpp
        INCLUDES third_party/toml11 "${MKW_AURORA_DIR}/include"
        LIBRARIES mkw_test_game Threads::Threads ${AURORA_SDL3_TARGET}
        DEFINITIONS AURORA TARGET_PC=1 NOMINMAX)
endif()

if(TARGET gx_fifo_tests)
    target_sources(gx_fifo_tests PRIVATE
        "${MKW_TEST_RUNTIME_DIR}/tests/gx_fifo_invalidation_tests.cpp"
        "${MKW_TEST_RUNTIME_DIR}/tests/gx_direct_draw_tests.cpp"
        "${MKW_TEST_RUNTIME_DIR}/tests/gx_vtx_shadow_tests.cpp"
        "${MKW_TEST_RUNTIME_DIR}/src/hle/gx/gx_fifo.cpp")
    target_include_directories(gx_fifo_tests PRIVATE
        "${MKW_AURORA_DIR}/tests" "${MKW_TEST_RUNTIME_DIR}/include"
        "${MKW_TEST_RUNTIME_DIR}/third_party/toml11")
    target_link_libraries(gx_fifo_tests PRIVATE mkw_test_game)
    set_target_properties(gx_fifo_tests PROPERTIES UNITY_BUILD OFF)
    if(MKW_PLATFORM_WINDOWS)
        target_link_libraries(gx_fifo_tests PRIVATE advapi32)
    endif()

    get_target_property(_mkw_gx_sources gx_fifo_tests SOURCES)
    get_target_property(_mkw_gx_source_dir gx_fifo_tests SOURCE_DIR)
    get_target_property(_mkw_gx_includes gx_fifo_tests INCLUDE_DIRECTORIES)
    get_target_property(_mkw_gx_links gx_fifo_tests LINK_LIBRARIES)
    set(_mkw_gx_encoder_sources)
    foreach(_mkw_gx_source IN LISTS _mkw_gx_sources)
        if(_mkw_gx_source MATCHES "(^|/)lib/")
            get_filename_component(_mkw_gx_absolute "${_mkw_gx_source}" ABSOLUTE
                BASE_DIR "${_mkw_gx_source_dir}")
            list(APPEND _mkw_gx_encoder_sources "${_mkw_gx_absolute}")
        endif()
    endforeach()

    add_executable(mkw_gx_texture_binding_tests
        "${MKW_TEST_RUNTIME_DIR}/tests/gx_texture_binding_tests.cpp"
        "${MKW_AURORA_DIR}/tests/gx_test_stubs.cpp"
        ${_mkw_gx_encoder_sources})
    add_executable(mkw_gx_sync_tests
        "${MKW_TEST_RUNTIME_DIR}/tests/gx_worker_tests.cpp"
        "${MKW_TEST_RUNTIME_DIR}/tests/gx_copy_tests.cpp"
        "${MKW_TEST_RUNTIME_DIR}/src/hle/gx/gx_worker.cpp"
        "${MKW_AURORA_DIR}/tests/gx_test_stubs.cpp"
        ${_mkw_gx_encoder_sources})
    target_compile_definitions(mkw_gx_sync_tests PRIVATE MKW_GX_COPY_TESTING=1)
    add_executable(mkw_gx_pure_native_tests
        "${MKW_TEST_RUNTIME_DIR}/tests/gx_pure_native_tests.cpp"
        "${MKW_AURORA_DIR}/tests/gx_test_stubs.cpp"
        ${_mkw_gx_encoder_sources})
    target_include_directories(mkw_gx_pure_native_tests PRIVATE "${MKW_TEST_RUNTIME_DIR}/src")
    foreach(_mkw_gx_test IN ITEMS mkw_gx_texture_binding_tests mkw_gx_sync_tests mkw_gx_pure_native_tests)
        target_include_directories(${_mkw_gx_test} PRIVATE
            ${_mkw_gx_includes} "${MKW_TEST_RUNTIME_DIR}/tests")
        target_compile_definitions(${_mkw_gx_test} PRIVATE AURORA TARGET_PC=1)
        target_compile_features(${_mkw_gx_test} PRIVATE cxx_std_20)
        target_link_libraries(${_mkw_gx_test} PRIVATE ${_mkw_gx_links} Threads::Threads)
        set_target_properties(${_mkw_gx_test} PROPERTIES UNITY_BUILD OFF)
        aurora_copy_runtime_dlls(${_mkw_gx_test})
        add_test(NAME ${_mkw_gx_test} COMMAND ${_mkw_gx_test})
        set_tests_properties(${_mkw_gx_test} PROPERTIES TIMEOUT 120)
    endforeach()

    mkw_add_test(mkw_gx_dl_cache_tests
        SOURCES tests/gx_dl_cache_tests.cpp
        INCLUDES third_party/toml11 "${MKW_AURORA_DIR}/include"
        LIBRARIES mkw_test_game xxHash::xxhash ${AURORA_SDL3_TARGET}
        DEFINITIONS AURORA TARGET_PC=1 NOMINMAX)
endif()

mkw_add_test(mkw_dsp_tests SOURCES tests/dsp_tests.cpp src/hle/audio/dsp_io.cpp INCLUDES src/hle/audio)

function(mkw_add_ax_mix_test target)
    mkw_add_test_program(${target} STD 17
        SOURCES tests/ax_mix_kernels_tests.cpp
        INCLUDES src/hle/audio
        ${ARGN})
    if(MKW_TEST_CAN_RUN)
        add_test(NAME ${target} COMMAND ${target})
    endif()
endfunction()

if(MKW_TEST_X86)
    mkw_add_ax_mix_test(mkw_ax_mix_kernels_tests OPTIONS -march=x86-64-v2)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
    mkw_add_ax_mix_test(mkw_ax_mix_kernels_tests DEFINITIONS MKW_AX_MIX_REQUIRE_NEON=1)
else()
    mkw_add_ax_mix_test(mkw_ax_mix_kernels_tests)
endif()

mkw_add_test(mkw_fiber_manager_tests
    SOURCES
        tests/fiber_manager_tests.cpp
        src/fiber_manager.cpp
        src/guest_jump.cpp
        src/hle/os/os_scheduler.cpp
        src/hle/os/os_host_call.cpp
        src/hle/storage/nand_callbacks.cpp
        src/hle/os/os_thread.cpp
    INCLUDES tests/fiber_support src third_party third_party/toml11
    LIBRARIES mkw_test_game Threads::Threads)
if(MKW_PLATFORM_MACOS_ARM64)
    target_sources(mkw_fiber_manager_tests PRIVATE "${MKW_TEST_RUNTIME_DIR}/src/platform/macos/co_switch.S")
elseif(TARGET mkw::libco)
    target_link_libraries(mkw_fiber_manager_tests PRIVATE mkw::libco)
endif()
mkw_add_test(mkw_audio_backend_ownership_tests
    SOURCES tests/audio_backend_ownership_tests.cpp src/audio_backend.cpp
    INCLUDES tests/host_io src)
mkw_add_test(mkw_network_receive_tests
    SOURCES tests/network_receive_tests.cpp
    INCLUDES src
    LIBRARIES mkw_test_game Threads::Threads ${MKW_TEST_SOCKET_LIBRARY})
set_tests_properties(mkw_fiber_manager_tests mkw_network_receive_tests PROPERTIES TIMEOUT 60)

add_test(NAME mkw_game_folders_tests COMMAND "${CMAKE_COMMAND}"
    "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/game_folders_tests"
    -P "${MKW_TEST_RUNTIME_DIR}/tests/game_folders_tests.cmake")

mkw_add_test(mkw_sc_serial_tests STD 17 SOURCES tests/sc_serial_tests.cpp)
mkw_add_test(mkw_input_expr_tests STD 17 SOURCES tests/test_expr.cpp src/input_expr.cpp)
# Match the runtime's float model so the bad-data guard is tested as shipped.
mkw_add_test(mkw_motion_trick_tests STD 17
    SOURCES tests/motion_trick_tests.cpp src/games/RMC/motion_trick_detector.cpp
    INCLUDES src/games/RMC
    OPTIONS $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-ffast-math>)

# The known-single float helpers are header-only; check them against the generic
# single-precision forms with the flags translated shards use. x86 builds one binary per
# CPU profile below (v2 has no FMA3), every other host one for its own ISA.
function(mkw_add_known_single_test target)
    mkw_add_test_program(${target} STD 17
        SOURCES tests/ppc_known_single_tests.cpp
        OPTIONS -O2 ${MKW_TEST_STRICT_FLOAT} -fno-slp-vectorize ${ARGN})
endfunction()
if(NOT MKW_TEST_X86)
    mkw_add_known_single_test(mkw_ppc_known_single_tests)
    if(MKW_TEST_CAN_RUN)
        add_test(NAME mkw_ppc_known_single_tests COMMAND mkw_ppc_known_single_tests)
    endif()
endif()

mkw_add_test(mkw_late_tick_start_tests SOURCES tests/late_tick_start_tests.cpp src/late_tick_start.cpp)
mkw_add_test(mkw_bluetooth_controller_tests SOURCES
    tests/bluetooth_controller_tests.cpp
    src/hle/bluetooth/bt_controller.cpp
    src/hle/bluetooth/bt_remote_link.cpp
    src/hle/bluetooth/bt_sdp.cpp)
mkw_add_test(virtual_remote_tests SOURCES
    tests/virtual_remote_tests.cpp
    src/wiimote/virtual_remote.cpp
    src/wiimote/wiimote_extension.cpp
    src/wiimote/wiimote_ext_crypto.cpp)

include("${CMAKE_CURRENT_LIST_DIR}/RemoteServiceTests.cmake")

# HostContext deliberately keeps the platform-specific context primitive out
# of fiber_manager.cpp. Exercise the Linux libco handoff directly so future
# refactors cannot silently remove its headers, implementation, or link edge.
if(MKW_PLATFORM_LINUX)
    mkw_add_test(mkw_linux_host_context_tests STD 17
        SOURCES tests/host_context_tests.cpp src/host_context.cpp
        INCLUDES third_party/libco
        LIBRARIES mkw::libco)
elseif(MKW_PLATFORM_WINDOWS)
    mkw_add_test(mkw_windows_host_context_tests STD 17
        SOURCES tests/host_context_tests.cpp src/host_context.cpp)
endif()

if(MKW_TEST_X86)
    # Probe at the base ISA, including OS support for AVX register state. Cross
    # builds execute target code only through a configured emulator.
    if(MKW_TEST_CAN_RUN)
        include(CheckCXXSourceRuns)
        include(CMakePushCheckState)
        cmake_push_check_state(RESET)
        set(CMAKE_REQUIRED_FLAGS "-march=x86-64")
        check_cxx_source_runs([=[
            #include <cpuid.h>
            int main() {
                unsigned a, b, c, d;
                if (__get_cpuid_max(0, nullptr) < 7 ||
                    __get_cpuid_max(0x80000000u, nullptr) < 0x80000001u)
                    return 1;
                __cpuid_count(1, 0, a, b, c, d);
                // v2 plus FMA, MOVBE, XSAVE, OSXSAVE, AVX and F16C.
                const unsigned leaf1 = (1u << 0) | (1u << 9) | (1u << 12) |
                    (1u << 13) | (1u << 19) | (1u << 20) | (1u << 22) |
                    (1u << 23) | (1u << 26) | (1u << 27) | (1u << 28) | (1u << 29);
                if ((c & leaf1) != leaf1) return 1;
                __cpuid_count(7, 0, a, b, c, d);
                const unsigned leaf7 = (1u << 3) | (1u << 5) | (1u << 8);
                if ((b & leaf7) != leaf7) return 1;
                __cpuid_count(0x80000001u, 0, a, b, c, d);
                if ((c & 0x21u) != 0x21u) return 1; // LAHF-SAHF and LZCNT.
                __asm__ __volatile__("xgetbv" : "=a"(a), "=d"(d) : "c"(0));
                return (a & 0x6u) == 0x6u ? 0 : 1;
            }
        ]=] MKW_HOST_SUPPORTS_X86_V3)
        cmake_pop_check_state()
    endif()
    if(MKW_TEST_CAN_RUN AND MKW_HOST_SUPPORTS_X86_V3)
        mkw_add_ax_mix_test(mkw_ax_mix_kernels_v3_tests OPTIONS -march=x86-64-v3)
    endif()

    # Compile the same oracle cases for both paths. The v2 binary proves the
    # scalar fallback stays free of FMA; the v3 binary checks the existing
    # vector intrinsic path against the same strict result.
    foreach(profile IN ITEMS v2 v3)
        mkw_add_test_program(mkw_ppc_pair_fma_${profile}_tests STD 17
            SOURCES tests/ppc_pair_fma_tests.cpp
            OPTIONS -march=x86-64-${profile} ${MKW_TEST_STRICT_FLOAT})
        mkw_add_known_single_test(mkw_ppc_known_single_${profile}_tests -march=x86-64-${profile})
        if(MKW_TEST_CAN_RUN AND (profile STREQUAL "v2" OR MKW_HOST_SUPPORTS_X86_V3))
            add_test(NAME mkw_ppc_pair_fma_${profile}_tests COMMAND mkw_ppc_pair_fma_${profile}_tests)
            add_test(NAME mkw_ppc_known_single_${profile}_tests COMMAND mkw_ppc_known_single_${profile}_tests)
        endif()
    endforeach()

    add_library(mkw_cpu_baseline_v2_compile OBJECT
        "${MKW_TEST_RUNTIME_DIR}/src/host_cpu_baseline.cpp")
    target_compile_features(mkw_cpu_baseline_v2_compile PRIVATE cxx_std_17)
    target_compile_definitions(mkw_cpu_baseline_v2_compile PRIVATE MKW_X86_CPU_PROFILE_V2=1)
    target_compile_options(mkw_cpu_baseline_v2_compile PRIVATE -march=x86-64-v2 -w)
    add_library(mkw_cpu_baseline_v4_compile OBJECT
        "${MKW_TEST_RUNTIME_DIR}/src/host_cpu_baseline.cpp")
    target_compile_features(mkw_cpu_baseline_v4_compile PRIVATE cxx_std_17)
    target_compile_definitions(mkw_cpu_baseline_v4_compile PRIVATE MKW_X86_CPU_PROFILE_V4=1)
    target_compile_options(mkw_cpu_baseline_v4_compile PRIVATE -w)
endif()

if(MKW_PLATFORM_MACOS)
    # Exercise the public host-memory contracts separately from translated products.
    if(MKW_PLATFORM_MACOS_ARM64)
        # Apple Silicon's context ABI is implemented by the local assembly backend.
        mkw_add_test(mkw_macos_context_abi_tests STD 17
            SOURCES tests/macos_context_abi_tests.cpp src/platform/macos/co_switch.S)
        mkw_add_test(mkw_macos_host_context_tests STD 17
            SOURCES tests/host_context_tests.cpp src/host_context.cpp src/platform/macos/co_switch.S)
    else()
        # Intel macOS follows the same System V AMD64 libco path as Linux.
        mkw_add_test(mkw_macos_host_context_tests STD 17
            SOURCES tests/host_context_tests.cpp src/host_context.cpp
            INCLUDES third_party/libco
            LIBRARIES mkw::libco)
    endif()
    mkw_add_test(mkw_macos_guest_flat_memory_tests STD 17
        SOURCES tests/macos_guest_flat_memory_tests.cpp src/guest_flat_memory_macos.cpp)
    mkw_add_test(mkw_macos_external_audio_tests STD 17
        SOURCES tests/macos_external_audio_tests.cpp src/games/RMC/external_audio_macos.cpp
        INCLUDES src/games/RMC)
endif()
