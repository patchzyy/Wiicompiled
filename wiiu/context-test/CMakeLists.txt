# Runs the runtime's real guest-fiber backend (runtime/src/host_context.cpp over libco's
# 32-bit PowerPC backend) on Cafe OS: ping-pong switching, callee-saved GPR/FPR
# preservation, C++ exceptions and deep recursion on a coroutine stack, and switch cost.
# No game code or assets.
#
#   cmake -G Ninja -S wiiu/context-test -B build-wiiu-context-test -DCMAKE_TOOLCHAIN_FILE=$PWD/cmake/wiiu.cmake
#   cmake --build build-wiiu-context-test
cmake_minimum_required(VERSION 3.21)
project(wiiu_context_test LANGUAGES C CXX)

if(NOT WIIU)
    message(FATAL_ERROR "Configure with -DCMAKE_TOOLCHAIN_FILE=<repo>/cmake/wiiu.cmake")
endif()

set(MKW_RUNTIME_DIR "${CMAKE_CURRENT_LIST_DIR}/../../runtime")

add_executable(wiiu_context_test
    src/main.cpp
    "${MKW_RUNTIME_DIR}/src/host_context.cpp"
    "${MKW_RUNTIME_DIR}/src/platform/wiiu/thread_local_wiiu.cpp"
    "${MKW_RUNTIME_DIR}/third_party/libco/libco.c")
target_include_directories(wiiu_context_test PRIVATE
    "${MKW_RUNTIME_DIR}/include" "${MKW_RUNTIME_DIR}/third_party/libco")
target_compile_features(wiiu_context_test PRIVATE cxx_std_20)
# No FMA contraction, so the reference loop and the coroutines round identically.
target_compile_options(wiiu_context_test PRIVATE -O2 -ffp-contract=off)
mkw_wiiu_create_rpx(wiiu_context_test)
