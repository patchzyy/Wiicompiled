# Runs Aurora's GX frontend and gfx layer on the GX2 backend (wiiu/aurora): GX2 starts on its
# own core, Aurora creates its WebGPU objects, and every frame the test clears the EFB
# through the GX API (GXSetCopyClear + GXCopyDisp) with a colour that cycles. The display
# copy reaches the TV and the GamePad. No game code or assets.
#
#   cmake -G Ninja -S wiiu/gx-test -B build-wiiu-gx-test -DCMAKE_TOOLCHAIN_FILE=$PWD/cmake/wiiu.cmake
#   cmake --build build-wiiu-gx-test
cmake_minimum_required(VERSION 3.21)
project(wiiu_gx_test LANGUAGES C CXX)

if(NOT WIIU)
    message(FATAL_ERROR "Configure with -DCMAKE_TOOLCHAIN_FILE=<repo>/cmake/wiiu.cmake")
endif()

set(MKW_AURORA_DIR "${CMAKE_CURRENT_LIST_DIR}/../../aurora-main")
include("${CMAKE_CURRENT_LIST_DIR}/../aurora/aurora_wiiu.cmake")

add_executable(wiiu_gx_test
    src/main.cpp
    src/selftest.cpp
    "${CMAKE_CURRENT_LIST_DIR}/../../runtime/src/platform/wiiu/atomic64_wiiu.c"
    $<TARGET_OBJECTS:aurora_wiiu_gx>
    $<TARGET_OBJECTS:aurora_wiiu_backend>)
target_include_directories(wiiu_gx_test PRIVATE
    ${MKW_AURORA_WIIU_INCLUDES} "${MKW_AURORA_WIIU_DIR}/platform" "${MKW_AURORA_WIIU_DIR}/gx2")
target_compile_definitions(wiiu_gx_test PRIVATE ${MKW_AURORA_WIIU_DEFINITIONS})
target_link_libraries(wiiu_gx_test PRIVATE ${MKW_AURORA_WIIU_LIBRARIES})
target_compile_features(wiiu_gx_test PRIVATE cxx_std_23)
target_compile_options(wiiu_gx_test PRIVATE -O2 -Wall)
mkw_wiiu_create_rpx(wiiu_gx_test)
