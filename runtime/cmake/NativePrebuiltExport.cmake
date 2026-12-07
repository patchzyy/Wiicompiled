# Maintainer-only: describe the configured aurora + third-party build so it can
# be harvested into a redistributable precompiled package.
#
# Enabled with -DMKW_NATIVE_PREBUILT_EXPORT_DIR=<dir>. It never changes what is
# compiled: it adds two never-built probe targets and writes plain text files
# describing (a) which library targets aurora produced and where their build
# outputs land, and (b) the exact compile/link interface a consumer of
# aurora::gx/pad/si/vi/mtx receives.
#
# Everything is taken from the real, fully configured project rather than
# hand-written, so the package cannot describe a graph the build does not have.
# The compile/link interface is read back out of build.ninja by
# launcher/Prepare-NativePrebuilt.ps1: generator expressions cannot be evaluated
# for a specific language by file(GENERATE), and $<LINK_ONLY:...> collapses to
# nothing outside a link context, so the generated buildsystem is the only place
# where the fully resolved, correctly ordered values exist.

if(NOT CMAKE_GENERATOR STREQUAL "Ninja")
    message(FATAL_ERROR "MKW_NATIVE_PREBUILT_EXPORT_DIR requires the Ninja generator")
endif()

# Enumerates every target defined anywhere in the configured directory-scope
# tree rooted at _dir (aurora-main plus whatever its providers FetchContent'ed,
# whose sources live under the build tree rather than under aurora-main). The
# walk follows real SUBDIRECTORIES properties instead of parsing files, so it
# cannot disagree with the configure that just ran. The names are candidates
# only - each is re-checked below (TARGET existence, library type) and against
# the link closure mkw_np_probe actually pulled in before anything ships.
function(mkw_collect_buildsystem_targets _root_dir _out_var)
    set(_candidates "")
    set(_visited "")
    set(_pending "${_root_dir}")
    while(_pending)
        list(POP_FRONT _pending _dir)
        get_filename_component(_dir "${_dir}" ABSOLUTE)
        if(_dir IN_LIST _visited)
            continue()
        endif()
        list(APPEND _visited "${_dir}")
        get_property(_scope_targets DIRECTORY "${_dir}" PROPERTY BUILDSYSTEM_TARGETS)
        if(_scope_targets)
            list(APPEND _candidates ${_scope_targets})
        endif()
        get_property(_children DIRECTORY "${_dir}" PROPERTY SUBDIRECTORIES)
        foreach(_child IN LISTS _children)
            if(NOT IS_ABSOLUTE "${_child}")
                set(_child "${_dir}/${_child}")
            endif()
            list(APPEND _pending "${_child}")
        endforeach()
    endwhile()
    set(${_out_var} "${_candidates}" PARENT_SCOPE)
endfunction()

set(_mkw_np_probe_dir "${CMAKE_BINARY_DIR}/native_prebuilt_probe")
file(MAKE_DIRECTORY "${_mkw_np_probe_dir}")
file(WRITE "${_mkw_np_probe_dir}/probe.cpp"
    "// Records the compile and link interface aurora's public targets hand to a\n"
    "// consumer. Building mkw_np_probe compiles exactly the aurora + third-party\n"
    "// closure the game products need, and proves the resulting archives link.\n"
    "int main() { return 0; }\n")

# Control: identical target with no aurora dependency. Subtracting its command
# line from the probe's isolates exactly the aurora-derived contribution.
add_executable(mkw_np_probe_control EXCLUDE_FROM_ALL "${_mkw_np_probe_dir}/probe.cpp")
set_target_properties(mkw_np_probe_control PROPERTIES UNITY_BUILD OFF)
target_compile_features(mkw_np_probe_control PRIVATE cxx_std_20)

add_executable(mkw_np_probe EXCLUDE_FROM_ALL "${_mkw_np_probe_dir}/probe.cpp")
set_target_properties(mkw_np_probe PROPERTIES UNITY_BUILD OFF)
target_compile_features(mkw_np_probe PRIVATE cxx_std_20)
# Exactly what mkw_runtime_common and the products link (PublicProducts.cmake)
# with one deliberate exception: the runtime's own libraries (pugixml, platform,
# libco) must not enter this closure, or their include paths and definitions
# would be recorded as part of the aurora interface. They are harvested on their
# own by mkw_np_export_runtime() below. The runtime's vendored Crypto++ does join
# this closure - ~150 translation units that are identical for every user under
# the pinned toolchain and flag set.
target_link_libraries(mkw_np_probe PRIVATE
    aurora::gx aurora::pad aurora::si aurora::vi aurora::mtx
    mkw::cryptopp)

get_filename_component(_mkw_np_aurora_dir "${MKW_AURORA_DIR}" ABSOLUTE)
mkw_collect_buildsystem_targets("${_mkw_np_aurora_dir}" _mkw_np_all_targets)
# mkw_cryptopp is defined by this runtime project, not under aurora-main, so
# the scan above cannot see it; it is appended explicitly. The type and closure
# checks below still apply to it.
list(APPEND _mkw_np_all_targets "mkw_cryptopp")
if(NOT _mkw_np_all_targets)
    message(FATAL_ERROR "No buildsystem targets were found under ${_mkw_np_aurora_dir}")
endif()
list(REMOVE_DUPLICATES _mkw_np_all_targets)
list(SORT _mkw_np_all_targets)

set(_mkw_np_lib_targets "")
foreach(_t IN LISTS _mkw_np_all_targets)
    if(NOT TARGET ${_t})
        continue()
    endif()
    get_target_property(_imported ${_t} IMPORTED)
    if(_imported)
        continue()
    endif()
    get_target_property(_type ${_t} TYPE)
    if(_type STREQUAL "STATIC_LIBRARY" OR _type STREQUAL "SHARED_LIBRARY" OR
       _type STREQUAL "MODULE_LIBRARY")
        list(APPEND _mkw_np_lib_targets ${_t})
    endif()
endforeach()
if(NOT _mkw_np_lib_targets)
    message(FATAL_ERROR "aurora produced no library targets to export")
endif()

set(_mkw_np_target_lines "")
foreach(_t IN LISTS _mkw_np_lib_targets)
    string(APPEND _mkw_np_target_lines
        "${_t}|$<TARGET_PROPERTY:${_t},TYPE>|$<TARGET_FILE:${_t}>|$<TARGET_LINKER_FILE:${_t}>\n")
endforeach()
file(GENERATE OUTPUT "${MKW_NATIVE_PREBUILT_EXPORT_DIR}/targets.txt"
    CONTENT "${_mkw_np_target_lines}")

# Dawn stays a prebuilt package on the consumer side too; record how this build
# resolved it so the consumer can reproduce the same imported target.
set(_mkw_np_dawn_line "")
if(TARGET dawn::webgpu_dawn)
    set(_mkw_np_dawn_line
        "$<TARGET_PROPERTY:dawn::webgpu_dawn,TYPE>|$<TARGET_FILE:dawn::webgpu_dawn>|$<TARGET_LINKER_FILE:dawn::webgpu_dawn>\n")
endif()
file(GENERATE OUTPUT "${MKW_NATIVE_PREBUILT_EXPORT_DIR}/dawn.txt"
    CONTENT "${_mkw_np_dawn_line}")

set(_mkw_np_dawn_config_dir "")
if(Dawn_DIR AND EXISTS "${Dawn_DIR}/DawnConfig.cmake")
    set(_mkw_np_dawn_config_dir "${Dawn_DIR}")
endif()

string(REPLACE ";" "," _mkw_np_lib_targets_csv "${_mkw_np_lib_targets}")
file(WRITE "${MKW_NATIVE_PREBUILT_EXPORT_DIR}/meta.txt"
    "aurora_dir=${_mkw_np_aurora_dir}\n"
    "runtime_dir=${CMAKE_CURRENT_SOURCE_DIR}\n"
    "binary_dir=${CMAKE_BINARY_DIR}\n"
    "dawn_config_dir=${_mkw_np_dawn_config_dir}\n"
    "dawn_prebuilt_source_dir=${dawn_prebuilt_SOURCE_DIR}\n"
    "aurora_sdl3_target=${AURORA_SDL3_TARGET}\n"
    "aurora_dawn_version=${AURORA_DAWN_VERSION}\n"
    "aurora_dawn_linkage=${AURORA_DAWN_LINKAGE}\n"
    "cxx_compiler=${CMAKE_CXX_COMPILER}\n"
    "cxx_compiler_version=${CMAKE_CXX_COMPILER_VERSION}\n"
    "library_targets=${_mkw_np_lib_targets_csv}\n")

message(STATUS "Native prebuilt export: ${MKW_NATIVE_PREBUILT_EXPORT_DIR}")

# The game-independent runtime half of the package, called from CMakeLists.txt once
# cmake/RuntimeCommon.cmake has defined the runtime targets. It writes:
#   runtime_targets.txt  "<target>|<archive>" for mkw_pugixml, mkw_platform and (Linux) mkw_libco;
#   runtime_objects.txt  the mkw_runtime_common object files, one per line, in link order, or
#                        nothing where those objects are tuned for the harvesting CPU (AArch64).
# The targets become build dependencies of mkw_np_probe rather than link dependencies, so
# building the probe compiles them while the probe/control command-line subtraction above still
# records nothing but the aurora + Crypto++ interface.
#
# Nothing game-derived may ever enter the package, so every source of an exported target must sit
# under runtime/src or runtime/third_party; translator output (data_sections_init.cpp and friends)
# compiles in PublicProducts.cmake's mkw_runtime_generated, never here.
function(mkw_np_export_runtime)
    get_filename_component(_runtime_dir "${CMAKE_CURRENT_SOURCE_DIR}" ABSOLUTE)
    set(_libraries mkw_pugixml mkw_platform)
    if(TARGET mkw_libco)
        list(APPEND _libraries mkw_libco)
    endif()
    set(_exported ${_libraries})
    if(MKW_RUNTIME_COMMON_REDISTRIBUTABLE)
        list(APPEND _exported mkw_runtime_common)
    endif()

    foreach(_target IN LISTS _exported)
        get_target_property(_imported ${_target} IMPORTED)
        if(_imported)
            message(FATAL_ERROR "The prebuilt export cannot harvest the imported target ${_target}")
        endif()
        get_target_property(_sources ${_target} SOURCES)
        foreach(_source IN LISTS _sources)
            if(NOT IS_ABSOLUTE "${_source}")
                set(_source "${_runtime_dir}/${_source}")
            endif()
            get_filename_component(_source "${_source}" ABSOLUTE)
            string(FIND "${_source}" "${_runtime_dir}/src/" _in_src)
            string(FIND "${_source}" "${_runtime_dir}/third_party/" _in_third_party)
            if(NOT _in_src EQUAL 0 AND NOT _in_third_party EQUAL 0)
                message(FATAL_ERROR
                    "${_target} compiles ${_source}, which is outside runtime/src and "
                    "runtime/third_party; it must not enter the redistributable package")
            endif()
        endforeach()
    endforeach()

    set(_target_lines "")
    foreach(_target IN LISTS _libraries)
        get_target_property(_type ${_target} TYPE)
        if(NOT _type STREQUAL "STATIC_LIBRARY")
            message(FATAL_ERROR "The prebuilt runtime library ${_target} is a ${_type}, not a static library")
        endif()
        string(APPEND _target_lines "${_target}|$<TARGET_LINKER_FILE:${_target}>\n")
    endforeach()
    file(GENERATE OUTPUT "${MKW_NATIVE_PREBUILT_EXPORT_DIR}/runtime_targets.txt"
        CONTENT "${_target_lines}")

    set(_object_lines "")
    if(MKW_RUNTIME_COMMON_REDISTRIBUTABLE)
        # TARGET_OBJECTS also lists clang's precompiled header (cmake_pch.hxx.pch), which is a
        # compiler cache rather than a link input; only real object files ship.
        set(_object_lines
            "$<JOIN:$<FILTER:$<TARGET_OBJECTS:mkw_runtime_common>,INCLUDE,\\.(obj|o)$>,\n>\n")
    endif()
    file(GENERATE OUTPUT "${MKW_NATIVE_PREBUILT_EXPORT_DIR}/runtime_objects.txt"
        CONTENT "${_object_lines}")

    add_dependencies(mkw_np_probe ${_exported})
    message(STATUS "Native prebuilt export includes the runtime: ${_exported}")
endfunction()
