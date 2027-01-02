cmake_minimum_required(VERSION 3.25)
project(fastgen LANGUAGES CXX ASM)

# only this computer and the helpers depend on the processor, the driver writes code for every target
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "fastgen requires a 64-bit processor")
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|X86_64|AMD64|amd64|x64)$" AND (WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "Linux"))
    set(FASTGEN_X86_PROFILE v3 CACHE STRING "processor level of the helpers: v2 or v3")
    set_property(CACHE FASTGEN_X86_PROFILE PROPERTY STRINGS v2 v3)
    if(NOT FASTGEN_X86_PROFILE MATCHES "^(v2|v3)$")
        message(FATAL_ERROR "FASTGEN_X86_PROFILE must be v2 or v3")
    endif()
    set(_arm64 OFF)
    set(_cpu -march=x86-64-${FASTGEN_X86_PROFILE})
    # the driver must run on either tier, regardless of the code it emits
    set(_driver_cpu -march=x86-64-v2)
    set(_wrappers support/wrappers.S)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$" AND (APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux"))
    if(APPLE)
        set(_default_cpu apple-m1)
    else()
        set(_default_cpu armv8-a)
    endif()
    set(FASTGEN_ARM_CPU ${_default_cpu} CACHE STRING "processor of the helpers: apple-m1 or armv8-a")
    set_property(CACHE FASTGEN_ARM_CPU PROPERTY STRINGS apple-m1 armv8-a)
    if(FASTGEN_ARM_CPU STREQUAL "armv8-a")
        set(_cpu -march=armv8-a)
    elseif(FASTGEN_ARM_CPU STREQUAL "apple-m1")
        set(_cpu -mcpu=apple-m1)
    else()
        message(FATAL_ERROR "FASTGEN_ARM_CPU must be apple-m1 or armv8-a")
    endif()
    set(_arm64 ON)
    set(_driver_cpu "")
    set(_wrappers support/wrappers_arm64.S)
else()
    message(FATAL_ERROR "fastgen requires Windows or Linux on x86-64, or Linux or macOS on arm64")
endif()

find_package(Python3 REQUIRED COMPONENTS Interpreter)
find_package(Threads REQUIRED)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(MKW_RUNTIME_INCLUDE "${CMAKE_CURRENT_SOURCE_DIR}/../runtime/include")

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
    DEPENDS support/generate.py support/support.cpp support/dispatch.cpp support/guards.cpp ${_headers}
    VERBATIM)

add_custom_target(fastgen_headers DEPENDS "${_generated}/helper_returns.inc")
add_library(fastgen_calls_table OBJECT support/calls_table.cpp)
add_dependencies(fastgen_calls_table fastgen_headers)
target_include_directories(fastgen_calls_table PRIVATE src support "${_generated}" "${MKW_RUNTIME_INCLUDE}")
target_compile_options(fastgen_calls_table PRIVATE -O2 ${_driver_cpu})
target_compile_definitions(fastgen_calls_table PRIVATE MKW_TRANSLATED_CODE=1 NOMINMAX)

set(_writers src/coff.cpp src/elf.cpp src/macho.cpp)
add_executable(fastgen src/main.cpp ${_writers} $<TARGET_OBJECTS:fastgen_calls_table>)
add_dependencies(fastgen fastgen_headers)
target_include_directories(fastgen PRIVATE "${_generated}")
target_compile_options(fastgen PRIVATE -O2 ${_driver_cpu})
target_link_libraries(fastgen PRIVATE Threads::Threads)
if(MINGW)
    target_link_options(fastgen PRIVATE -municode -static)
endif()

set(_support support/support.cpp support/unwind.cpp support/guards.cpp ${_wrappers} ${_parts})
set(_options -O2 -fno-fast-math -ffp-contract=off)
if(NOT _arm64)
    list(APPEND _options -mno-red-zone)
endif()
foreach(_part RANGE 12)
    # split the sound chip instructions to bound compile time
    add_library(fastgen_dsp_${_part} OBJECT support/dsp_ops.cpp)
    target_compile_definitions(fastgen_dsp_${_part} PRIVATE PART=${_part})
    target_compile_options(fastgen_dsp_${_part} PRIVATE ${_cpu} ${_options} -fconstexpr-steps=100000000)
    target_include_directories(fastgen_dsp_${_part} PRIVATE "${MKW_RUNTIME_INCLUDE}")
    list(APPEND _support $<TARGET_OBJECTS:fastgen_dsp_${_part}>)
endforeach()
add_library(fastgen_dispatch OBJECT support/dispatch.cpp)
target_compile_definitions(fastgen_dispatch PRIVATE NOMINMAX)
target_compile_options(fastgen_dispatch PRIVATE ${_cpu} ${_options})
target_include_directories(fastgen_dispatch PRIVATE support "${MKW_RUNTIME_INCLUDE}")
add_library(fastgen_support STATIC ${_support} $<TARGET_OBJECTS:fastgen_dispatch>)
add_dependencies(fastgen_support fastgen_headers)
target_compile_definitions(fastgen_support PRIVATE NOMINMAX MKW_TRANSLATED_CODE=1)
target_compile_options(fastgen_support PRIVATE ${_cpu} "$<$<COMPILE_LANGUAGE:CXX>:${_options}>")
target_include_directories(fastgen_support PRIVATE support "${_generated}" "${MKW_RUNTIME_INCLUDE}")

add_executable(fastgen_object_tests EXCLUDE_FROM_ALL tests/object_tests.cpp ${_writers})
# these run the code they emit
if(_arm64)
    set(_backend_tests fastgen_arm64_tests)
    add_executable(fastgen_arm64_tests EXCLUDE_FROM_ALL tests/a64_tests.cpp ${_wrappers})
else()
    set(_backend_tests fastgen_x64_tests)
    add_executable(fastgen_x64_tests EXCLUDE_FROM_ALL tests/x64_tests.cpp ${_wrappers})
endif()
add_executable(fastgen_calls_tests EXCLUDE_FROM_ALL tests/calls_tests.cpp $<TARGET_OBJECTS:fastgen_calls_table>)
add_executable(fastgen_reader_tests EXCLUDE_FROM_ALL tests/reader_tests.cpp $<TARGET_OBJECTS:fastgen_calls_table>)
add_executable(fastgen_driver_tests EXCLUDE_FROM_ALL tests/driver_tests.cpp)

# generate both native objects once even when the two links run in parallel
set(_dsp_fixture "dsp_fixture${CMAKE_CXX_OUTPUT_EXTENSION}")
set(_guard_fixture "guard_fixture${CMAKE_CXX_OUTPUT_EXTENSION}")
add_custom_command(
    OUTPUT "${_dsp_fixture}" "${_guard_fixture}"
    COMMAND fastgen_object_tests "${_dsp_fixture}" "${_guard_fixture}"
    DEPENDS fastgen_object_tests
    VERBATIM)
add_custom_target(fastgen_link_fixtures DEPENDS "${_dsp_fixture}" "${_guard_fixture}")
set_source_files_properties("${_dsp_fixture}" "${_guard_fixture}" PROPERTIES EXTERNAL_OBJECT TRUE)
add_executable(fastgen_dsp_link_test EXCLUDE_FROM_ALL tests/dsp_link_test.cpp "${_dsp_fixture}")
add_executable(fastgen_guard_link_test EXCLUDE_FROM_ALL tests/guard_link_test.cpp support/unwind.cpp "${_guard_fixture}")
set(_link_tests fastgen_dsp_link_test fastgen_guard_link_test)
foreach(_test IN LISTS _link_tests)
    add_dependencies(${_test} fastgen_link_fixtures)
    target_include_directories(${_test} PRIVATE "${MKW_RUNTIME_INCLUDE}")
    target_compile_definitions(${_test} PRIVATE NOMINMAX)
endforeach()
add_custom_target(fastgen_link_tests
    COMMAND fastgen_dsp_link_test
    COMMAND fastgen_guard_link_test
    DEPENDS ${_link_tests}
    COMMENT "Running native DSP and guard link tests"
    VERBATIM)

set(_tests fastgen_driver_tests fastgen_object_tests ${_backend_tests} fastgen_calls_tests fastgen_reader_tests ${_link_tests})
add_custom_target(fastgen_tests DEPENDS ${_tests})
foreach(_test IN LISTS _tests)
    add_dependencies(${_test} fastgen_headers)
    target_include_directories(${_test} PRIVATE src support "${_generated}")
    target_compile_options(${_test} PRIVATE ${_driver_cpu})
    if(MINGW)
        target_link_options(${_test} PRIVATE -static)
    endif()
endforeach()
