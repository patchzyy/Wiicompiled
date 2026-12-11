# Measures what paired-single emulation costs on the Espresso. The same 4x4 matrix times
# vector kernel runs three ways: through the runtime's PSQ and paired-single helpers on
# guest addresses (what translated code does), as native paired-single assembly (what a
# PPC-to-PPC backend could emit), and as plain C floats. Results go to the UDP log.
# No game code or assets.
#
#   cmake -G Ninja -S wiiu/ps-bench -B build-wiiu-ps-bench -DCMAKE_TOOLCHAIN_FILE=$PWD/cmake/wiiu.cmake
#   cmake --build build-wiiu-ps-bench
cmake_minimum_required(VERSION 3.21)
project(wiiu_ps_bench LANGUAGES C CXX ASM)

if(NOT WIIU)
    message(FATAL_ERROR "Configure with -DCMAKE_TOOLCHAIN_FILE=<repo>/cmake/wiiu.cmake")
endif()

set(MKW_RUNTIME_DIR "${CMAKE_CURRENT_LIST_DIR}/../../runtime")

add_executable(wiiu_ps_bench
    src/main.cpp
    src/native_kernel.S
    "${CMAKE_CURRENT_LIST_DIR}/../memory-test/src/runtime_stubs.cpp"
    "${MKW_RUNTIME_DIR}/src/memory.cpp"
    "${MKW_RUNTIME_DIR}/src/guest_flat_memory_wiiu.cpp"
    "${MKW_RUNTIME_DIR}/src/platform/wiiu/thread_local_wiiu.cpp")
target_include_directories(wiiu_ps_bench PRIVATE
    "${MKW_RUNTIME_DIR}/include" "${MKW_RUNTIME_DIR}/src" "${MKW_RUNTIME_DIR}/..")
target_compile_features(wiiu_ps_bench PRIVATE cxx_std_20)
target_compile_definitions(wiiu_ps_bench PRIVATE TARGET_PC)
target_compile_options(wiiu_ps_bench PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-O2>)
# The assembler still knows the 750CL paired-single instructions GCC no longer emits.
set_source_files_properties(src/native_kernel.S PROPERTIES COMPILE_OPTIONS "-Wa,-m750cl")
mkw_wiiu_create_rpx(wiiu_ps_bench)
