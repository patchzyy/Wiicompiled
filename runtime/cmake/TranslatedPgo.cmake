# Profile-guided optimisation of the translated shards.
#
# scripts/Update-TranslatedProfile.ps1 records a clang instrumentation profile from headless races
# and stores it, merged and compressed, as runtime/pgo/<game id>.profdata.tar.xz. Every build of
# that game, including the one an installation runs on the user's machine, then compiles the
# translated code with it. A profile only steers inlining, block layout and hot/cold placement; it
# never changes what the code computes, and the FP options of the translated targets stay as they are.
#
# Functions are named after their guest address, so another game or region would read the counts of
# unrelated code. Only Mario Kart Wii gets a profile, every other game compiles unprofiled.
#
# A profile recorded from older translator output still applies: clang drops the counts of every
# function whose control flow no longer matches (those compile as unprofiled code) and uses the
# rest. A profile the compiler cannot read at all, a missing file or a non-clang compiler
# turns PGO off with a status message instead of failing the build.
#
#   MKW_TRANSLATED_PGO=AUTO      use MKW_TRANSLATED_PGO_PROFILE when the compiler accepts it (default)
#   MKW_TRANSLATED_PGO=OFF       no profile
#   MKW_TRANSLATED_PGO=GENERATE  instrumented training build (see scripts/Update-TranslatedProfile.ps1)

set(MKW_TRANSLATED_PGO "AUTO" CACHE STRING
    "Profile-guided optimisation of translated code: AUTO, OFF or GENERATE")
set_property(CACHE MKW_TRANSLATED_PGO PROPERTY STRINGS AUTO OFF GENERATE)
# Empty selects the shipped profile; an absolute default would go stale when the workspace moves.
set(MKW_TRANSLATED_PGO_PROFILE "" CACHE FILEPATH
    "Translated-code profile: a .profdata file, or a .tar.xz holding exactly one (empty: the one runtime/pgo has for this game)")

# Filled below and consumed by TranslatedCode.cmake and PublicProducts.cmake.
set(MKW_TRANSLATED_PGO_COMPILE_OPTIONS "")
set(MKW_TRANSLATED_PGO_GENERATE OFF)
set(MKW_TRANSLATED_PGO_ORDER "")

function(mkw_translated_pgo_disable reason)
    message(STATUS "Translated-code PGO: off (${reason})")
endfunction()

# Sets out_var to a readable .profdata path for MKW_TRANSLATED_PGO_PROFILE, or to "" with a reason.
function(mkw_translated_pgo_resolve_profile out_var reason_var)
    set(${out_var} "" PARENT_SCOPE)
    set(_profile "${MKW_TRANSLATED_PGO_PROFILE}")
    if(NOT _profile)
        set(_profile "${MKW_RUNTIME_SOURCE_DIR}/pgo/${MKW_GAME_ID}.profdata.tar.xz")
    endif()
    if(NOT EXISTS "${_profile}" OR IS_DIRECTORY "${_profile}")
        set(${reason_var} "no profile at '${_profile}'" PARENT_SCOPE)
        return()
    endif()
    if(NOT _profile MATCHES "\\.tar\\.xz$")
        set(${out_var} "${_profile}" PARENT_SCOPE)
        return()
    endif()
    # Extracted under a directory named after the archive's hash, so the compile command (and with
    # it every translated object) changes exactly when the shipped profile does.
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_profile}")
    file(SHA256 "${_profile}" _hash)
    string(SUBSTRING "${_hash}" 0 16 _hash)
    set(_dir "${CMAKE_BINARY_DIR}/translated_pgo/${_hash}")
    if(NOT EXISTS "${_dir}/.extracted")
        file(REMOVE_RECURSE "${_dir}")
        file(MAKE_DIRECTORY "${_dir}")
        execute_process(
            COMMAND "${CMAKE_COMMAND}" -E tar xf "${_profile}"
            WORKING_DIRECTORY "${_dir}"
            RESULT_VARIABLE _rc OUTPUT_QUIET ERROR_QUIET)
        if(NOT _rc EQUAL 0)
            file(REMOVE_RECURSE "${_dir}")
            set(${reason_var} "could not extract '${_profile}'" PARENT_SCOPE)
            return()
        endif()
        file(TOUCH "${_dir}/.extracted")
    endif()
    file(GLOB _extracted LIST_DIRECTORIES false "${_dir}/*.profdata")
    list(LENGTH _extracted _count)
    if(NOT _count EQUAL 1)
        set(${reason_var} "'${_profile}' does not hold exactly one .profdata" PARENT_SCOPE)
        return()
    endif()
    set(${out_var} "${_extracted}" PARENT_SCOPE)
endfunction()

if(MKW_TRANSLATED_PGO STREQUAL "OFF")
    mkw_translated_pgo_disable("MKW_TRANSLATED_PGO=OFF")
elseif(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # GCC reads -fprofile-use as a .gcda directory; the shipped profile is clang's format.
    mkw_translated_pgo_disable("${CMAKE_CXX_COMPILER_ID} is not clang")
elseif(MKW_TRANSLATED_PGO STREQUAL "GENERATE")
    set(MKW_TRANSLATED_PGO_GENERATE ON)
    set(MKW_TRANSLATED_PGO_COMPILE_OPTIONS -fprofile-generate)
    message(STATUS "Translated-code PGO: instrumented training build")
elseif(MKW_TRANSLATED_PGO STREQUAL "AUTO")
    mkw_translated_pgo_resolve_profile(_mkw_pgo_profdata _mkw_pgo_reason)
    if(NOT _mkw_pgo_profdata)
        mkw_translated_pgo_disable("${_mkw_pgo_reason}")
    else()
        # A profile from a newer LLVM, or a damaged one, is a hard compile error; probe it once per
        # profile and compiler instead of letting every translated object fail.
        file(SHA256 "${_mkw_pgo_profdata}" _mkw_pgo_hash)
        string(SUBSTRING "${_mkw_pgo_hash}" 0 16 _mkw_pgo_hash)
        string(MAKE_C_IDENTIFIER "MKW_TRANSLATED_PGO_USABLE_${_mkw_pgo_hash}_${CMAKE_CXX_COMPILER_VERSION}" _mkw_pgo_check)
        include(CheckCXXSourceCompiles)
        include(CMakePushCheckState)
        cmake_push_check_state(RESET)
        set(CMAKE_REQUIRED_FLAGS "\"-fprofile-use=${_mkw_pgo_profdata}\"")
        set(CMAKE_REQUIRED_QUIET ON)
        check_cxx_source_compiles("int main() { return 0; }" ${_mkw_pgo_check})
        cmake_pop_check_state()
        if(NOT ${_mkw_pgo_check})
            mkw_translated_pgo_disable("the compiler cannot read ${_mkw_pgo_profdata}")
        else()
            # Stale counts are expected after translator changes and are not worth a warning per function.
            set(MKW_TRANSLATED_PGO_COMPILE_OPTIONS
                "-fprofile-use=${_mkw_pgo_profdata}"
                -Wno-profile-instr-out-of-date -Wno-profile-instr-unprofiled -Wno-profile-instr-missing
                -Wno-backend-plugin)
            message(STATUS "Translated-code PGO: using ${_mkw_pgo_profdata}")

            # Older archives contain only the instrumentation profile.
            get_filename_component(_mkw_profile_dir "${_mkw_pgo_profdata}" DIRECTORY)
            get_filename_component(_mkw_profile_name "${_mkw_pgo_profdata}" NAME_WLE)
            set(_mkw_order "${_mkw_profile_dir}/${_mkw_profile_name}.order")
            if(MKW_PLATFORM_WINDOWS AND MKW_HOST_IS_X86_64 AND MINGW AND EXISTS "${_mkw_order}")
                include(CheckLinkerFlag)
                # Overrides can omit symbols from the training build.
                check_linker_flag(CXX "LINKER:--Xlink=/ignore:4037" MKW_SUPPORTS_COFF_ORDER)
                if(MKW_SUPPORTS_COFF_ORDER)
                    set(MKW_TRANSLATED_PGO_ORDER "${_mkw_order}")
                    list(APPEND MKW_TRANSLATED_PGO_COMPILE_OPTIONS -ffunction-sections)
                endif()
            endif()
        endif()
    endif()
else()
    message(FATAL_ERROR "MKW_TRANSLATED_PGO must be AUTO, OFF or GENERATE, not '${MKW_TRANSLATED_PGO}'")
endif()
