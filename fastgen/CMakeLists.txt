# fastgen turns the translator's c++ into object files. both parts are built once per sdk, never per game:
#   fastgen          the tool
#   fastgen_support  the helpers its output calls, for every game the same
cmake_minimum_required(VERSION 3.25)
project(fastgen LANGUAGES CXX ASM)

set(MKW_RUNTIME_INCLUDE "${CMAKE_CURRENT_SOURCE_DIR}/../runtime/include")
set(FASTGEN_X86_PROFILE v3 CACHE STRING "processor level of the helpers: v2 or v3")
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(CMAKE_CXX_STANDARD 20)

set(_generated "${CMAKE_CURRENT_BINARY_DIR}/support")
set(_parts)
foreach(_part RANGE 5)
    list(APPEND _parts "${_generated}/helpers_${_part}.cpp")
endforeach()
file(GLOB _headers CONFIGURE_DEPENDS "${MKW_RUNTIME_INCLUDE}/isa/*" "${MKW_RUNTIME_INCLUDE}/guest_abi/*"
    "${MKW_RUNTIME_INCLUDE}/memory*.h")
add_custom_command(
    OUTPUT ${_parts} "${_generated}/helpers.txt" "${_generated}/helper_returns.inc"
        "${_generated}/generated/guest_symbols_translated.inc"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/support/generate.py"
        "${MKW_RUNTIME_INCLUDE}" "${_generated}"
    DEPENDS support/generate.py ${_headers}
    VERBATIM)

add_executable(fastgen src/main.cpp src/coff.cpp "${_generated}/helper_returns.inc")
target_include_directories(fastgen PRIVATE "${_generated}")
target_compile_options(fastgen PRIVATE -O2 -march=x86-64-v2 -w)
target_link_options(fastgen PRIVATE -static)

set(_support support/support.cpp support/wrappers.S ${_parts})
foreach(_part RANGE 12)
    # every instruction of the sound chip, in thirteen parts because one is slow to compile
    add_library(fastgen_dsp_${_part} OBJECT support/dsp_ops.cpp)
    target_compile_definitions(fastgen_dsp_${_part} PRIVATE PART=${_part})
    target_compile_options(fastgen_dsp_${_part} PRIVATE -O2 -ffast-math -w -march=x86-64-${FASTGEN_X86_PROFILE}
        -fconstexpr-steps=100000000)
    target_include_directories(fastgen_dsp_${_part} PRIVATE "${MKW_RUNTIME_INCLUDE}")
    list(APPEND _support $<TARGET_OBJECTS:fastgen_dsp_${_part}>)
endforeach()
add_library(fastgen_support STATIC ${_support})
target_compile_definitions(fastgen_support PRIVATE NOMINMAX MKW_TRANSLATED_CODE=1)
target_compile_options(fastgen_support PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-O2 -fno-fast-math -ffp-contract=off
    -mno-red-zone -w -march=x86-64-${FASTGEN_X86_PROFILE}>)
target_include_directories(fastgen_support PRIVATE support "${_generated}" "${MKW_RUNTIME_INCLUDE}")
