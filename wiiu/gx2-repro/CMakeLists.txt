# Replays one captured draw with bare GX2 calls, to tell whether the console's GPU hangs on that
# draw alone (no Aurora, no shader translator, no game code). The game writes the capture
# (sd:/wiiu/apps/Wiicompiled/capture.bin) when sd:/wiiu/apps/Wiicompiled/gpu_capture holds
# "<pipeline label part> <index count>"; see gx2_commands.cpp. The capture is the user's own
# data and stays on the SD card.
#
#   cmake -G Ninja -S wiiu/gx2-repro -B build-wiiu-gx2-repro -DCMAKE_TOOLCHAIN_FILE=$PWD/cmake/wiiu.cmake
#   cmake --build build-wiiu-gx2-repro
cmake_minimum_required(VERSION 3.21)
project(wiiu_gx2_repro LANGUAGES C CXX)

if(NOT WIIU)
    message(FATAL_ERROR "Configure with -DCMAKE_TOOLCHAIN_FILE=<repo>/cmake/wiiu.cmake")
endif()

add_executable(wiiu_gx2_repro src/main.cpp)
target_compile_features(wiiu_gx2_repro PRIVATE cxx_std_20)
target_compile_options(wiiu_gx2_repro PRIVATE -O2 -Wall)
mkw_wiiu_create_wuhb(wiiu_gx2_repro
    NAME "Wiicompiled GX2 draw replay"
    SHORT_NAME "WC GX2 replay"
    AUTHOR "Wiicompiled")
