# Writes sdk-info.json and netplay-build.txt, which every SDK has in its root. WiiWizard compares
# them with what a game was built from, to see whether it is outdated and what has to be redone.
# Used for all platforms, so the values mean the same everywhere. Run it from the checkout the SDK
# is made of, with the toolchain and prebuilt package that go into the SDK:
#   cmake -DRID=win-x64 -DTOOLCHAIN_DIR=<dir> [-DTOOLCHAIN_FOLDERS=CMake;Ninja;llvm-mingw]
#         -DNATIVE_PREBUILT_DIR=<package> -DOUTPUT_DIR=<dir> [-DSDK_VERSION=<version>]
#         [-DCPPWINRT_DIR=<dir>] [-DCPU_PROFILE=<profile>] -P Launcher/SdkInfo.cmake
cmake_minimum_required(VERSION 3.25)
include("${CMAKE_CURRENT_LIST_DIR}/../runtime/cmake/NativePrebuiltGames.cmake")

# the oldest WiiWizard that can build with this SDK. raise it when the SDK layout changes.
set(MIN_WIIWIZARD "0.1.0-nightly.1")

get_filename_component(_repo "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
set(_runtime "${_repo}/runtime")

foreach(_name IN ITEMS TOOLCHAIN_DIR NATIVE_PREBUILT_DIR OUTPUT_DIR)
    if(NOT ${_name})
        message(FATAL_ERROR "Pass -D${_name}=<directory>")
    endif()
    get_filename_component(${_name} "${${_name}}" ABSOLUTE)
endforeach()
if(NOT RID MATCHES "^(win-x64|linux-x64|linux-arm64|osx-arm64|osx-x64)$")
    message(FATAL_ERROR "RID must be win-x64, linux-x64, linux-arm64, osx-arm64 or osx-x64, not '${RID}'")
endif()
if(NOT SDK_VERSION)
    file(READ "${CMAKE_CURRENT_LIST_DIR}/Directory.Build.props" _props)
    if(_props MATCHES "<Version>([^<]+)</Version>")
        set(SDK_VERSION "${CMAKE_MATCH_1}")
    endif()
endif()
if(NOT SDK_VERSION MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+(-nightly\\.[0-9]+)?$")
    message(FATAL_ERROR "The SDK version must look like 1.2.3 or 1.2.3-nightly.4, not '${SDK_VERSION}'")
endif()
# runtime/CMakeLists.txt uses the same default.
if(NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "12.0")
endif()

function(read_commit out_var directory)
    # without its own .git, git would answer for the repository around it
    if(NOT EXISTS "${directory}/.git")
        message(FATAL_ERROR "Not a git checkout: ${directory}")
    endif()
    execute_process(COMMAND git -C "${directory}" rev-parse HEAD
        OUTPUT_VARIABLE _commit OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
    set(${out_var} "${_commit}" PARENT_SCOPE)
endfunction()

# the files below the folders in ARGN, relative to root and without build output.
function(list_files out_var root)
    set(_files "")
    foreach(_folder IN LISTS ARGN)
        file(GLOB_RECURSE _found LIST_DIRECTORIES false RELATIVE "${root}" "${root}/${_folder}/*")
        if(NOT _found)
            message(FATAL_ERROR "No files in ${root}/${_folder}")
        endif()
        list(APPEND _files ${_found})
    endforeach()
    list(FILTER _files EXCLUDE REGEX "(^|/)(\\.|(bin|obj)/)")
    set(${out_var} "${_files}" PARENT_SCOPE)
endfunction()

# the toolchain as it ships, byte for byte.
function(hash_toolchain out_var)
    set(_patterns "")
    if(TOOLCHAIN_FOLDERS)
        foreach(_folder IN LISTS TOOLCHAIN_FOLDERS)
            list(APPEND _patterns "${TOOLCHAIN_DIR}/${_folder}/*")
        endforeach()
    else()
        set(_patterns "${TOOLCHAIN_DIR}/*")
    endif()
    file(GLOB_RECURSE _files LIST_DIRECTORIES false RELATIVE "${TOOLCHAIN_DIR}" ${_patterns})
    # the visual c++ runtime comes from the machine that packages and does not touch what gets compiled
    list(FILTER _files EXCLUDE REGEX "(^|/)(concrt|msvcp|vccorlib|vcruntime)[^/]*\\.dll$")
    if(NOT _files)
        message(FATAL_ERROR "The toolchain is empty: ${TOOLCHAIN_DIR}")
    endif()
    list(SORT _files COMPARE STRING CASE SENSITIVE)
    set(_lines "wiicompiled-toolchain-v1\n")
    foreach(_file IN LISTS _files)
        if(IS_SYMLINK "${TOOLCHAIN_DIR}/${_file}")
            file(READ_SYMLINK "${TOOLCHAIN_DIR}/${_file}" _target)
            string(APPEND _lines "${_file} -> ${_target}\n")
        else()
            file(SHA256 "${TOOLCHAIN_DIR}/${_file}" _hash)
            string(APPEND _lines "${_file} ${_hash}\n")
        endif()
    endforeach()
    string(SHA256 _hash "${_lines}")
    set(${out_var} "${_hash}" PARENT_SCOPE)
endfunction()

# a value of provenance.json, which windows powershell starts with a byte order mark.
file(READ "${NATIVE_PREBUILT_DIR}/provenance.json" _provenance)
string(FIND "${_provenance}" "{" _start)
string(SUBSTRING "${_provenance}" ${_start} -1 _provenance)
foreach(_field IN ITEMS FlagFingerprint DawnRuntimeSha256 AuroraSourceFingerprint ThirdPartySourceFingerprint)
    string(JSON _${_field} GET "${_provenance}" ${_field})
endforeach()
string(JSON _packaged_profile ERROR_VARIABLE _error GET "${_provenance}" RuntimeCpuProfile)
string(JSON _packaged_runtime ERROR_VARIABLE _no_runtime GET "${_provenance}" RuntimeSourceFingerprint)
if(NOT CPU_PROFILE)
    set(CPU_PROFILE native)
    if(NOT _no_runtime)
        set(CPU_PROFILE "${_packaged_profile}")
    endif()
endif()

mkw_check_games("${_runtime}")
mkw_runtime_fingerprint(_shared_runtime "${_runtime}" "${CPPWINRT_DIR}" "${CPU_PROFILE}")
if(NOT _no_runtime)
    if(NOT _shared_runtime STREQUAL _packaged_runtime)
        message(FATAL_ERROR
            "The prebuilt runtime (${_packaged_runtime}) was not built from this checkout (${_shared_runtime})")
    endif()
    mkw_check_game_archives("${NATIVE_PREBUILT_DIR}" "${_runtime}")
endif()

file(READ "${_runtime}/include/guest_abi/abi_version.h" _abi)
if(NOT _abi MATCHES "MKW_GUEST_ABI_VERSION[ \t]+([0-9]+)")
    message(FATAL_ERROR "abi_version.h has no MKW_GUEST_ABI_VERSION")
endif()
set(_guest_abi "${CMAKE_MATCH_1}")

# what makes compiled game code unusable
hash_toolchain(_shared_toolchain)
list_files(_files "${_runtime}" include/guest_abi include/isa)
list(APPEND _files include/ppc_isa_memory.h include/guest_callback_state.h cmake/TranslatedCode.cmake)
mkw_hash_lines(_lines "${_runtime}" ${_files})
string(SHA256 _shared_compile
    "toolchain ${_shared_toolchain}\nflags ${_FlagFingerprint}\ncpu_profile ${CPU_PROFILE}\n${_lines}")

# what decides the translator's output
list_files(_translator_files "${_repo}" translator/src Launcher/WiiCompiled.Setup.Common)
list(FILTER _translator_files INCLUDE REGEX "(\\.cs|\\.csproj|/Signatures\\.jsonl)$")
mkw_hash_files(_shared_translator "wiicompiled-translator-v1" "${_repo}" ${_translator_files})

# the libraries every game links
mkw_hash_lines(_lines "${_repo}" runtime/cmake/MbedTLSPin.cmake aurora-main/extern/CMakeLists.txt)
string(SHA256 _shared_native
    "aurora ${_AuroraSourceFingerprint}\nthird_party ${_ThirdPartySourceFingerprint}\ndawn ${_DawnRuntimeSha256}\n${_lines}")

# compiled or copied for every game. assets/pipeline is only for Mario Kart Wii.
list_files(_files "${_runtime}" game resources assets)
list(FILTER _files EXCLUDE REGEX "^assets/pipeline/")
mkw_hash_files(_shared_glue "wiicompiled-glue-v1" "${_runtime}" ${_files})

# what both players of a netplay game must share, the same on every platform
read_commit(_commit "${_repo}")
read_commit(_aurora_commit "${_repo}/aurora-main")
mkw_runtime_fingerprint_inputs(_files "${_runtime}")
list_files(_game_files "${_runtime}" game)
mkw_hash_lines(_runtime_lines "${_runtime}" ${_files} ${_game_files})
mkw_hash_lines(_translator_lines "${_repo}" ${_translator_files})
string(SHA256 _netplay "aurora ${_aurora_commit}\n${_runtime_lines}${_translator_lines}")

string(SHA256 _build_id "${_commit}")
string(TOUPPER "${_build_id}" _build_id)
mkw_games_manifest(_games "${_runtime}/src/games")

set(_info "{}")
string(JSON _info SET "${_info}" schema 1)
string(JSON _info SET "${_info}" version "\"${SDK_VERSION}\"")
string(JSON _info SET "${_info}" commit "\"${_commit}\"")
string(JSON _info SET "${_info}" minWiiWizard "\"${MIN_WIIWIZARD}\"")
string(JSON _info SET "${_info}" guestAbi ${_guest_abi})
string(JSON _info SET "${_info}" buildId "\"${_build_id}\"")
string(JSON _info SET "${_info}" netplay "\"${_netplay}\"")
string(JSON _info SET "${_info}" games "${_games}")
string(JSON _info SET "${_info}" rid "\"${RID}\"")
string(JSON _info SET "${_info}" shared "{}")
foreach(_name IN ITEMS compile translator runtime native glue toolchain)
    string(JSON _info SET "${_info}" shared ${_name} "\"${_shared_${_name}}\"")
endforeach()
file(WRITE "${OUTPUT_DIR}/sdk-info.json" "${_info}\n")
file(WRITE "${OUTPUT_DIR}/netplay-build.txt" "${_build_id}\n")
