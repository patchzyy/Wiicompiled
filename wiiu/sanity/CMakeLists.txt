# Wii U toolchain sanity check: logs over OSReport/UDP and compiles a small GLSL
# shader pair with CafeGLSL. No game code or assets.
#
#   cmake -G Ninja -S wiiu/sanity -B build-wiiu-sanity -DCMAKE_TOOLCHAIN_FILE=$PWD/cmake/wiiu.cmake
#   cmake --build build-wiiu-sanity
#
# The toolchain path must be absolute: CMake resolves a relative one against the build
# directory. Needs CafeGLSL 1.0 (static library) in portlibs/wiiu.
cmake_minimum_required(VERSION 3.21)
project(wiiu_sanity LANGUAGES C CXX)

if(NOT WIIU)
    message(FATAL_ERROR "Configure with -DCMAKE_TOOLCHAIN_FILE=<repo>/cmake/wiiu.cmake")
endif()

find_package(cafeglsl CONFIG REQUIRED)

add_executable(wiiu_sanity src/main.cpp)
target_compile_features(wiiu_sanity PRIVATE cxx_std_17)
target_link_libraries(wiiu_sanity PRIVATE cafeglsl::cafeglsl)
mkw_wiiu_create_wuhb(wiiu_sanity
    NAME "Wiicompiled Wii U sanity check"
    SHORT_NAME "WC sanity"
    AUTHOR "Wiicompiled")
