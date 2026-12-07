# Runs the runtime's real guest memory system (runtime/src/memory.cpp with the Wii U
# backend runtime/src/guest_flat_memory_wiiu.cpp) on Cafe OS and checks the Wii memory
# map: mirrors, MEM2, the Kamek overlay, the locked cache, MMIO policy and the flat
# helpers translated code uses. No game code or assets.
#
#   cmake -G Ninja -S wiiu/memory-test -B build-wiiu-memory-test -DCMAKE_TOOLCHAIN_FILE=$PWD/cmake/wiiu.cmake
#   cmake --build build-wiiu-memory-test
cmake_minimum_required(VERSION 3.21)
project(wiiu_memory_test LANGUAGES C CXX)

if(NOT WIIU)
    message(FATAL_ERROR "Configure with -DCMAKE_TOOLCHAIN_FILE=<repo>/cmake/wiiu.cmake")
endif()

set(MKW_RUNTIME_DIR "${CMAKE_CURRENT_LIST_DIR}/../../runtime")

add_executable(wiiu_memory_test
    src/main.cpp
    src/runtime_stubs.cpp
    "${MKW_RUNTIME_DIR}/src/memory.cpp"
    "${MKW_RUNTIME_DIR}/src/guest_flat_memory_wiiu.cpp")
target_include_directories(wiiu_memory_test PRIVATE
    "${MKW_RUNTIME_DIR}/include" "${MKW_RUNTIME_DIR}/src" "${MKW_RUNTIME_DIR}/..")
target_compile_features(wiiu_memory_test PRIVATE cxx_std_20)
# elf2rpl cannot represent PowerPC TLS relocations, and under Cafe OS r2 (the
# local-exec thread pointer) is the SDA2 base anyway, so native thread_local does not
# work yet. This test is single-threaded, so plain globals behave identically here.
target_compile_definitions(wiiu_memory_test PRIVATE TARGET_PC thread_local=)
target_compile_options(wiiu_memory_test PRIVATE -O2)
mkw_wiiu_create_rpx(wiiu_memory_test)
