cmake_minimum_required(VERSION 3.25)
project(fastgen LANGUAGES CXX ASM)

if(NOT WIN32 AND NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "fastgen requires Windows or Linux")
endif()
if(NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|X86_64|AMD64|amd64|x64)$" OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "fastgen requires x86-64")
endif()

set(FASTGEN_X86_PROFILE v3 CACHE STRING "processor level of the helpers: v2 or v3")
set_property(CACHE FASTGEN_X86_PROFILE PROPERTY STRINGS v2 v3)
if(NOT FASTGEN_X86_PROFILE MATCHES "^(v2|v3)$")
    message(FATAL_ERROR "FASTGEN_X86_PROFILE must be v2 or v3")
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
target_compile_options(fastgen_calls_table PRIVATE -O2 -march=x86-64-v2)
target_compile_definitions(fastgen_calls_table PRIVATE MKW_TRANSLATED_CODE=1 NOMINMAX)

# keep the names in the exam report in sync with the reader
set(_all_ops)
foreach(_header src/ir.h src/x64_ops.h)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/${_header}")
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/${_header}" _text)
    string(REGEX REPLACE "//[^\n]*" "" _text "${_text}")
    string(REGEX MATCHALL "O_[A-Z0-9_]+" _ops "${_text}")
    list(APPEND _all_ops ${_ops})
endforeach()
list(REMOVE_DUPLICATES _all_ops)
set(_names "")
foreach(_op IN LISTS _all_ops)
    string(SUBSTRING "${_op}" 2 -1 _name)
    string(TOLOWER "${_name}" _name)
    string(APPEND _names "names[${_op}] = \"${_name}\";\n")
endforeach()
file(GENERATE OUTPUT "${_generated}/operation_names.inc" CONTENT "${_names}")

# the driver must run on either tier, regardless of the code it emits
set(_writers src/coff.cpp src/elf.cpp)
add_executable(fastgen src/main.cpp ${_writers} $<TARGET_OBJECTS:fastgen_calls_table>)
add_dependencies(fastgen fastgen_headers)
target_include_directories(fastgen PRIVATE "${_generated}")
target_compile_options(fastgen PRIVATE -O2 -march=x86-64-v2)
target_link_libraries(fastgen PRIVATE Threads::Threads)
if(MINGW)
    target_link_options(fastgen PRIVATE -municode -static)
endif()

set(_support support/support.cpp support/unwind.cpp support/guards.cpp support/wrappers.S ${_parts})
set(_cpu -march=x86-64-${FASTGEN_X86_PROFILE})
set(_options -O2 -fno-fast-math -ffp-contract=off -mno-red-zone)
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
add_executable(fastgen_x64_tests EXCLUDE_FROM_ALL tests/x64_tests.cpp support/wrappers.S)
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

set(_tests fastgen_driver_tests fastgen_object_tests fastgen_x64_tests fastgen_calls_tests fastgen_reader_tests ${_link_tests})
add_custom_target(fastgen_tests DEPENDS ${_tests})
foreach(_test IN LISTS _tests)
    add_dependencies(${_test} fastgen_headers)
    target_include_directories(${_test} PRIVATE src support "${_generated}")
    target_compile_options(${_test} PRIVATE -march=x86-64-v2)
    if(MINGW)
        target_link_options(${_test} PRIVATE -static)
    endif()
endforeach()
