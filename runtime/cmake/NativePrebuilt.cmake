# Consume a precompiled aurora + third-party package instead of compiling
# aurora-main and its extern/ tree.
#
# Produced by launcher/Prepare-NativePrebuilt.ps1 with the same toolchain and the
# same canonical flag set the consuming build uses, which is what makes a single
# package valid for every user. The translated shards and the products still
# compile locally and still link targets named aurora::gx / aurora::pad /
# aurora::si / aurora::vi / aurora::mtx. The package may also carry the native
# runtime archive; cmake/RuntimeLibrary.cmake decides whether it can be used.
#
# The aurora and dependency source trees are still present in the workspace - the
# runtime includes aurora headers directly - so the package records include
# directories as tokens (@AURORA@, @RUNTIME@, @DEPS@, @PKG@) that resolve here
# rather than baking a maintainer machine's paths into a redistributable.

get_filename_component(MKW_NP_PACKAGE_DIR "${MKW_NATIVE_PREBUILT_DIR}" ABSOLUTE)
if(NOT EXISTS "${MKW_NP_PACKAGE_DIR}/native_prebuilt.cmake")
    message(FATAL_ERROR
        "MKW_NATIVE_PREBUILT_DIR does not contain native_prebuilt.cmake: ${MKW_NP_PACKAGE_DIR}")
endif()

# The package ships as <workspace>/Dependencies/native_prebuilt, next to the
# pinned sources it was built against.
get_filename_component(MKW_NP_DEPS_DIR "${MKW_NP_PACKAGE_DIR}" DIRECTORY)
get_filename_component(MKW_NP_AURORA_DIR "${MKW_AURORA_DIR}" ABSOLUTE)
get_filename_component(MKW_NP_RUNTIME_DIR "${CMAKE_CURRENT_LIST_DIR}" DIRECTORY)

include("${MKW_NP_PACKAGE_DIR}/native_prebuilt.cmake")

function(mkw_np_resolve out_var)
    set(_resolved "")
    foreach(_item IN LISTS ARGN)
        string(REPLACE "@PKG@" "${MKW_NP_PACKAGE_DIR}" _item "${_item}")
        string(REPLACE "@AURORA@" "${MKW_NP_AURORA_DIR}" _item "${_item}")
        string(REPLACE "@RUNTIME@" "${MKW_NP_RUNTIME_DIR}" _item "${_item}")
        string(REPLACE "@DEPS@" "${MKW_NP_DEPS_DIR}" _item "${_item}")
        list(APPEND _resolved "${_item}")
    endforeach()
    set(${out_var} "${_resolved}" PARENT_SCOPE)
endfunction()

mkw_np_resolve(_mkw_np_includes ${MKW_NP_INCLUDE_DIRECTORIES})
mkw_np_resolve(_mkw_np_links ${MKW_NP_LINK_LIBRARIES})
mkw_np_resolve(_mkw_np_dawn_config ${MKW_NP_DAWN_CONFIG_DIR})
set(MKW_NP_RUNTIME_ARCHIVE_PATH "")
if(MKW_NP_RUNTIME_ARCHIVE)
    mkw_np_resolve(MKW_NP_RUNTIME_ARCHIVE_PATH "${MKW_NP_RUNTIME_ARCHIVE}")
endif()
if(NOT MKW_PLATFORM_WINDOWS)
    if(NOT MKW_NP_MBEDTLS_LIBRARIES OR NOT MKW_NP_MBEDTLS_INCLUDE_DIR)
        message(FATAL_ERROR
            "The Linux native prebuilt package has no Mbed TLS archives; regenerate it with Prepare-NativePrebuilt.sh")
    endif()
    file(SHA256 "${CMAKE_CURRENT_LIST_DIR}/MbedTLSPin.cmake" _mkw_np_current_mbedtls_fingerprint)
    if(NOT MKW_NP_MBEDTLS_FINGERPRINT STREQUAL _mkw_np_current_mbedtls_fingerprint)
        message(FATAL_ERROR "The native prebuilt Mbed TLS version differs from this workspace; regenerate the package")
    endif()
    mkw_np_resolve(_mkw_np_mbedtls_links ${MKW_NP_MBEDTLS_LIBRARIES})
    mkw_np_resolve(_mkw_np_mbedtls_include ${MKW_NP_MBEDTLS_INCLUDE_DIR})
    foreach(_archive IN LISTS _mkw_np_mbedtls_links)
        if(NOT EXISTS "${_archive}")
            message(FATAL_ERROR "The native prebuilt package is missing Mbed TLS archive: ${_archive}")
        endif()
    endforeach()
    if(NOT IS_DIRECTORY "${_mkw_np_mbedtls_include}")
        message(FATAL_ERROR "The native prebuilt package is missing Mbed TLS headers: ${_mkw_np_mbedtls_include}")
    endif()
    target_include_directories(mkw_mbedtls SYSTEM INTERFACE "${_mkw_np_mbedtls_include}")
    target_link_libraries(mkw_mbedtls INTERFACE ${_mkw_np_mbedtls_links})
endif()

foreach(_dir IN LISTS _mkw_np_includes)
    if(NOT IS_DIRECTORY "${_dir}")
        message(FATAL_ERROR
            "The precompiled package expects an include directory that this workspace "
            "does not have: ${_dir}")
    endif()
endforeach()

# Dawn's own packaged config (DawnTargets.cmake) links dawn::webgpu_dawn against
# Threads::Threads directly. A from-source aurora build resolves that as a side effect of
# add_subdirectory(aurora-main) pulling in Dawn's own CMakeLists.txt; this mode never runs that
# subdirectory at all, so nothing else would ever define it (verified directly: configuring without
# this fails with "The link interface of target dawn::webgpu_dawn contains: Threads::Threads but
# the target was not found"). find_package(Threads) is one of CMake's most basic finder modules, so
# this is safe on every platform this package format targets, not just the one that first hit
# the failure.
if(MKW_PLATFORM_WINDOWS AND NOT DEFINED CMAKE_HAVE_LIBC_PTHREAD)
    # mingw-w64 keeps pthreads in winpthreads' libpthread, never in the C runtime. Seeding the
    # finder's cached results with exactly what its three try_compile probes conclude there
    # saves about a second of every fresh configure.
    set(CMAKE_HAVE_LIBC_PTHREAD "" CACHE INTERNAL "Test CMAKE_HAVE_LIBC_PTHREAD")
    set(CMAKE_HAVE_PTHREADS_CREATE "" CACHE INTERNAL "Have library pthreads")
    set(CMAKE_HAVE_PTHREAD_CREATE 1 CACHE INTERNAL "Have library pthread")
endif()
find_package(Threads REQUIRED)

# Dawn is a prebuilt package on both sides; resolve the same install tree the
# package was built against so its imported target (and therefore
# webgpu_dawn.dll / dxcompiler.dll / dxil.dll) is available exactly as a
# from-source aurora build would provide it.
if(NOT EXISTS "${_mkw_np_dawn_config}/DawnConfig.cmake")
    message(FATAL_ERROR "Prebuilt Dawn package is missing DawnConfig.cmake: ${_mkw_np_dawn_config}")
endif()
set(_mkw_np_saved_find_global ${CMAKE_FIND_PACKAGE_TARGETS_GLOBAL})
set(CMAKE_FIND_PACKAGE_TARGETS_GLOBAL ON)
find_package(Dawn REQUIRED CONFIG PATHS "${_mkw_np_dawn_config}" NO_DEFAULT_PATH)
set(CMAKE_FIND_PACKAGE_TARGETS_GLOBAL ${_mkw_np_saved_find_global})
if(NOT TARGET dawn::webgpu_dawn)
    message(FATAL_ERROR "Prebuilt Dawn package did not provide dawn::webgpu_dawn")
endif()

# One interface target carries the whole compile/link surface. The public aurora
# names then reduce to aliases of it, which keeps the link line free of the
# fivefold duplication that giving each of them the full list would produce.
add_library(mkw_native_prebuilt INTERFACE IMPORTED GLOBAL)
set_target_properties(mkw_native_prebuilt PROPERTIES
    INTERFACE_INCLUDE_DIRECTORIES "${_mkw_np_includes}"
    INTERFACE_COMPILE_DEFINITIONS "${MKW_NP_COMPILE_DEFINITIONS}"
    INTERFACE_COMPILE_OPTIONS "${MKW_NP_COMPILE_OPTIONS}"
    INTERFACE_LINK_LIBRARIES "${_mkw_np_links}"
    INTERFACE_LINK_OPTIONS "${MKW_NP_LINK_OPTIONS}")

foreach(_target IN LISTS MKW_NP_AURORA_TARGETS)
    add_library(${_target} INTERFACE IMPORTED GLOBAL)
    set_target_properties(${_target} PROPERTIES INTERFACE_LINK_LIBRARIES mkw_native_prebuilt)
endforeach()

# The vendored Crypto++ ships precompiled alongside aurora: under the fixed
# toolchain its archive is identical for every user, so compiling ~150 of its
# translation units locally buys nothing. Only the archive is consumed here -
# the vendored headers still ship in the workspace because first-party TUs
# include them directly (runtime/include/wii_es_crypto.h).
if(NOT MKW_CRYPTOPP_INTERFACE_DEFINITIONS)
    message(FATAL_ERROR
        "The prebuilt consumer requires MKW_CRYPTOPP_INTERFACE_DEFINITIONS from "
        "the top-level CMakeLists.txt; without them first-party TUs would compile "
        "against Crypto++ headers configured differently than the archive.")
endif()
file(GLOB _mkw_np_cryptopp_archives "${MKW_NP_PACKAGE_DIR}/lib/libmkw_cryptopp.a")
list(LENGTH _mkw_np_cryptopp_archives _mkw_np_cryptopp_count)
if(NOT _mkw_np_cryptopp_count EQUAL 1)
    message(FATAL_ERROR
        "The precompiled package must contain exactly one libmkw_cryptopp.a: "
        "${MKW_NP_PACKAGE_DIR}")
endif()
if(NOT TARGET mkw_cryptopp)
    add_library(mkw_cryptopp STATIC IMPORTED GLOBAL)
    set_target_properties(mkw_cryptopp PROPERTIES
        IMPORTED_LOCATION "${_mkw_np_cryptopp_archives}"
        INTERFACE_INCLUDE_DIRECTORIES "${MKW_NP_RUNTIME_DIR}/third_party"
        INTERFACE_COMPILE_DEFINITIONS "${MKW_CRYPTOPP_INTERFACE_DEFINITIONS}")
    add_library(mkw::cryptopp ALIAS mkw_cryptopp)
endif()
# The aggregate link list carries the same archive once more (the harvest probe
# linked it, so the probe-vs-control diff includes it). Repeating a static
# archive on the link line is harmless; the second pass resolves no members.

list(LENGTH _mkw_np_links _mkw_np_link_count)
message(STATUS
    "Aurora and third-party libraries come from the precompiled package "
    "(${_mkw_np_link_count} link inputs); they are not compiled here")
