if(NOT MKW_HOST_IS_X86_64 OR MKW_PLATFORM_MACOS OR NOT TARGET mkw_runtime)
    message(FATAL_ERROR "The SDK requires a Windows or Linux x86-64 source build")
endif()

find_package(Python3 3.10 REQUIRED COMPONENTS Interpreter)
set(FASTGEN_X86_PROFILE "${MKW_CPU_PROFILE}" CACHE STRING "SDK CPU profile" FORCE)
add_subdirectory("${MKW_RUNTIME_SOURCE_DIR}/../fastgen" fastgen EXCLUDE_FROM_ALL)

# the guard runs before any code compiled for the selected profile
add_library(mkw_sdk_cpu OBJECT "${MKW_CPU_BASELINE_SOURCE}")
target_compile_features(mkw_sdk_cpu PRIVATE cxx_std_17)
target_compile_options(mkw_sdk_cpu PRIVATE -march=x86-64)
if(MKW_CPU_PROFILE STREQUAL "v2")
    target_compile_definitions(mkw_sdk_cpu PRIVATE MKW_X86_CPU_PROFILE_V2=1)
endif()

# capture the resolved link arguments, including implicit crt and standard libraries.
# the builder replaces the probe object and retains all native registrations.
set(_probe "${CMAKE_CURRENT_BINARY_DIR}/sdk_probe.cpp")
file(CONFIGURE OUTPUT "${_probe}" CONTENT "int main() { return 0; }\n")
add_executable(mkw_sdk_probe EXCLUDE_FROM_ALL "${_probe}" $<TARGET_OBJECTS:mkw_sdk_cpu>)
target_link_libraries(mkw_sdk_probe PRIVATE mkw_runtime fastgen_support)
mkw_runtime_link_dependencies(mkw_sdk_probe PRIVATE)
set(_capture "${MKW_RUNTIME_SOURCE_DIR}/../Launcher/sdk_link.py")
set_target_properties(mkw_sdk_probe PROPERTIES
    CXX_LINKER_LAUNCHER "${Python3_EXECUTABLE};${_capture}"
    LINK_DEPENDS "${_capture}"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/sdk-bin"
    SKIP_BUILD_RPATH ON)
if(MKW_PLATFORM_WINDOWS)
    set_target_properties(mkw_sdk_probe PROPERTIES WIN32_EXECUTABLE TRUE)
    target_link_libraries(mkw_sdk_probe PRIVATE
        dbghelp user32 winmm ws2_32 iphlpapi secur32 crypt32 windowsapp bthprops cfgmgr32)
    file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/sdk-dlls.txt"
        CONTENT "$<JOIN:$<TARGET_RUNTIME_DLLS:mkw_sdk_probe>,\n>\n")
else()
    target_link_options(mkw_sdk_probe PRIVATE -static-libgcc -static-libstdc++)
    target_link_options(fastgen PRIVATE -static-libgcc -static-libstdc++)
endif()

set(_games "")
foreach(_game IN LISTS MKW_RUNTIME_GAMES)
    string(APPEND _games "${_game}|$<TARGET_FILE:mkw_runtime_${_game}>\n")
endforeach()
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/sdk-games.txt" CONTENT "${_games}")
add_custom_target(mkw_sdk DEPENDS mkw_sdk_probe)
if(MKW_CPU_PROFILE STREQUAL "v2")
    add_dependencies(mkw_sdk fastgen)
endif()
