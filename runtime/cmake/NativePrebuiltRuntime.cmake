# Consume the game-independent runtime half of a precompiled native_prebuilt package: the
# mkw_pugixml, mkw_platform (and on Linux mkw_libco) archives plus the mkw_runtime_common objects.
#
# Included from CMakeLists.txt before those targets would be compiled from source, which is then
# skipped for every target defined here. A package without native_prebuilt_runtime.cmake (an older
# harvest) leaves the runtime compiled locally, exactly as before.
#
# The interfaces below are hand-written mirrors of the from-source definitions in CMakeLists.txt,
# the same way cmake/NativePrebuilt.cmake mirrors mkw_cryptopp, and they are deliberately not
# harvested from build.ninja: none of these targets is linked by mkw_np_probe, so the aurora
# compile/link interface that probe records stays free of runtime include paths and definitions.
#
# mkw_runtime_common stays an object library on this side too. The products add its objects with
# $<TARGET_OBJECTS:mkw_runtime_common>, so every runtime object - and every static initializer in
# it - is linked unconditionally in exactly the from-source order, which a .a archive would only
# guarantee with whole-archive linking. The package and the workspace sources are matched before
# any of this is used (RuntimeSourceFingerprint in provenance.json, checked by LocalBuild.ps1 and
# local-build.sh, re-harvested by Build-Installer.ps1 and build-appimage.sh).

get_filename_component(_mkw_npr_package "${MKW_NATIVE_PREBUILT_DIR}" ABSOLUTE)
get_filename_component(_mkw_npr_runtime "${CMAKE_CURRENT_LIST_DIR}" DIRECTORY)
set(_mkw_npr_description "${_mkw_npr_package}/native_prebuilt_runtime.cmake")
if(NOT EXISTS "${_mkw_npr_description}")
    message(STATUS "The precompiled package carries no runtime libraries; the runtime is compiled here")
    return()
endif()

set(MKW_NP_RUNTIME_LIBRARIES "")
set(MKW_NP_RUNTIME_COMMON_OBJECTS "")
include("${_mkw_npr_description}")

foreach(_mkw_npr_library IN LISTS MKW_NP_RUNTIME_LIBRARIES)
    if(NOT _mkw_npr_library MATCHES "^(mkw_pugixml|mkw_platform|mkw_libco)$")
        message(FATAL_ERROR "The precompiled package describes an unknown runtime library: ${_mkw_npr_library}")
    endif()
    set(_mkw_npr_archive "${_mkw_npr_package}/lib/lib${_mkw_npr_library}.a")
    if(NOT EXISTS "${_mkw_npr_archive}")
        message(FATAL_ERROR "The precompiled package is missing ${_mkw_npr_archive}")
    endif()
    add_library(${_mkw_npr_library} STATIC IMPORTED GLOBAL)
    set_target_properties(${_mkw_npr_library} PROPERTIES IMPORTED_LOCATION "${_mkw_npr_archive}")
endforeach()

if(TARGET mkw_pugixml)
    set_target_properties(mkw_pugixml PROPERTIES
        INTERFACE_INCLUDE_DIRECTORIES "${_mkw_npr_runtime}/third_party/pugixml"
        INTERFACE_COMPILE_FEATURES cxx_std_17)
    add_library(mkw::pugixml ALIAS mkw_pugixml)
endif()
if(TARGET mkw_libco)
    set_target_properties(mkw_libco PROPERTIES
        INTERFACE_INCLUDE_DIRECTORIES "${_mkw_npr_runtime}/third_party/libco")
    add_library(mkw::libco ALIAS mkw_libco)
endif()
if(TARGET mkw_platform)
    set_target_properties(mkw_platform PROPERTIES
        INTERFACE_INCLUDE_DIRECTORIES "${_mkw_npr_runtime}/include"
        INTERFACE_COMPILE_FEATURES cxx_std_17)
endif()

set(_mkw_npr_objects "")
if(MKW_NP_RUNTIME_COMMON_OBJECTS)
    foreach(_mkw_npr_object IN LISTS MKW_NP_RUNTIME_COMMON_OBJECTS)
        set(_mkw_npr_object "${_mkw_npr_package}/${_mkw_npr_object}")
        if(NOT EXISTS "${_mkw_npr_object}")
            message(FATAL_ERROR "The precompiled package is missing ${_mkw_npr_object}")
        endif()
        list(APPEND _mkw_npr_objects "${_mkw_npr_object}")
    endforeach()
    add_library(mkw_runtime_common OBJECT IMPORTED GLOBAL)
    set_target_properties(mkw_runtime_common PROPERTIES IMPORTED_OBJECTS "${_mkw_npr_objects}")
endif()

list(LENGTH _mkw_npr_objects _mkw_npr_object_count)
message(STATUS
    "Runtime libraries come from the precompiled package (${MKW_NP_RUNTIME_LIBRARIES}; "
    "${_mkw_npr_object_count} mkw_runtime_common objects); they are not compiled here")
