# CMake toolchain file for native Wii U (Cafe OS) builds with devkitPPC + wut.
#
# Pass it on the first configure:
#   cmake -G Ninja -S <src> -B <build> -DCMAKE_TOOLCHAIN_FILE=<absolute path>/cmake/wiiu.cmake
#
# Build output is an .elf; mkw_wiiu_create_rpx/_wuhb turn it into what Cafe OS loads.
#
# It does not depend on devkitPro's own CMake scripts (WiiU.cmake), which only run from
# devkitPro's msys2, so a plain Windows, Linux or macOS CMake with Ninja is enough.
# wut.specs is not used either: it reads DEVKITPRO from the environment at link time,
# so its linker options are passed directly below instead.
#
# devkitPro is looked up in this order: -DDEVKITPRO=..., the DEVKITPRO environment
# variable, then the default install location of the host.
#
# Helpers for CMakeLists.txt files:
#   mkw_wiiu_create_rpx(<target>)
#   mkw_wiiu_create_wuhb(<target> [NAME ..] [SHORT_NAME ..] [AUTHOR ..] [ICON ..]
#                        [TV_SPLASH ..] [DRC_SPLASH ..] [CONTENT ..])

cmake_minimum_required(VERSION 3.21)

set(CMAKE_SYSTEM_NAME Generic)
set(CMAKE_SYSTEM_PROCESSOR powerpc)
set(CMAKE_SYSTEM_VERSION 1)

# Platform markers. WIIU/CAFEOS/WUT match the names devkitPro's CMake uses.
set(WIIU TRUE)
set(CAFEOS TRUE)
set(WUT TRUE)
set(MKW_TARGET_WIIU TRUE)

# --- Locate devkitPro --------------------------------------------------------
if(NOT DEVKITPRO)
    if(DEFINED ENV{DEVKITPRO} AND NOT "$ENV{DEVKITPRO}" STREQUAL "")
        set(DEVKITPRO "$ENV{DEVKITPRO}")
    elseif(CMAKE_HOST_WIN32 AND EXISTS "C:/devkitPro/opt/devkitpro/devkitPPC")
        # Layout of the devkitPro pacman installer without msys2.
        set(DEVKITPRO "C:/devkitPro/opt/devkitpro")
    elseif(CMAKE_HOST_WIN32 AND EXISTS "C:/devkitPro/devkitPPC")
        set(DEVKITPRO "C:/devkitPro")
    else()
        set(DEVKITPRO "/opt/devkitpro")
    endif()
endif()
file(TO_CMAKE_PATH "${DEVKITPRO}" DEVKITPRO)
# MSYS-style /c/... paths come from a devkitPro msys2 environment variable.
if(CMAKE_HOST_WIN32 AND DEVKITPRO MATCHES "^/([a-zA-Z])/(.*)$")
    set(DEVKITPRO "${CMAKE_MATCH_1}:/${CMAKE_MATCH_2}")
endif()
set(DEVKITPRO "${DEVKITPRO}" CACHE PATH "devkitPro root" FORCE)

set(DEVKITPPC "${DEVKITPRO}/devkitPPC")
set(WUT_ROOT "${DEVKITPRO}/wut")
set(MKW_WIIU_PORTLIBS "${DEVKITPRO}/portlibs/wiiu")
set(MKW_PPC_PORTLIBS "${DEVKITPRO}/portlibs/ppc")

if(NOT EXISTS "${DEVKITPPC}/bin")
    message(FATAL_ERROR "devkitPPC not found in '${DEVKITPPC}'. Install wiiu-dev or pass -DDEVKITPRO=<path>.")
endif()
if(NOT EXISTS "${WUT_ROOT}/share/wut.ld")
    message(FATAL_ERROR "wut not found in '${WUT_ROOT}'. Install the wut package.")
endif()

# Make the variables survive try_compile(), which re-reads this file in a fresh project.
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES DEVKITPRO)

# --- Compilers and binutils -------------------------------------------------
if(CMAKE_HOST_WIN32)
    set(_mkw_exe ".exe")
else()
    set(_mkw_exe "")
endif()
set(_mkw_prefix "${DEVKITPPC}/bin/powerpc-eabi-")

set(CMAKE_C_COMPILER   "${_mkw_prefix}gcc${_mkw_exe}")
set(CMAKE_CXX_COMPILER "${_mkw_prefix}g++${_mkw_exe}")
set(CMAKE_ASM_COMPILER "${_mkw_prefix}gcc${_mkw_exe}")
set(CMAKE_AR      "${_mkw_prefix}gcc-ar${_mkw_exe}" CACHE FILEPATH "" FORCE)
set(CMAKE_RANLIB  "${_mkw_prefix}gcc-ranlib${_mkw_exe}" CACHE FILEPATH "" FORCE)
set(CMAKE_NM      "${_mkw_prefix}gcc-nm${_mkw_exe}" CACHE FILEPATH "" FORCE)
set(CMAKE_OBJCOPY "${_mkw_prefix}objcopy${_mkw_exe}" CACHE FILEPATH "" FORCE)
set(CMAKE_OBJDUMP "${_mkw_prefix}objdump${_mkw_exe}" CACHE FILEPATH "" FORCE)
set(CMAKE_STRIP   "${_mkw_prefix}strip${_mkw_exe}" CACHE FILEPATH "" FORCE)

find_program(MKW_WIIU_ELF2RPL elf2rpl HINTS "${DEVKITPRO}/tools/bin" NO_CMAKE_FIND_ROOT_PATH)

# Post-link step that replaces conditional traps with nop (see the script for why).
set(MKW_WIIU_NOP_TRAPS_SCRIPT "${CMAKE_CURRENT_LIST_DIR}/wiiu_nop_cond_traps.py")
find_program(MKW_WIIU_PYTHON NAMES python3 python NO_CMAKE_FIND_ROOT_PATH)
find_program(MKW_WIIU_WUHBTOOL wuhbtool HINTS "${DEVKITPRO}/tools/bin" NO_CMAKE_FIND_ROOT_PATH)

# Configure checks only compile; linking an .elf needs a real entry point.
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)

# --- Flags ------------------------------------------------------------------
# Espresso: three PPC750CL cores with paired singles.
set(MKW_WIIU_ARCH_FLAGS "-mcpu=750 -meabi -mhard-float")
# No if-conversion: GCC otherwise turns "if (x) __builtin_trap();" (libstdc++ shared_ptr
# overflow checks, among others) into conditional trap instructions (tweq and friends).
# Cemu 2.6 stops the thread at any tw, taken or not; the hardware does not care.
set(MKW_WIIU_COMMON_FLAGS "${MKW_WIIU_ARCH_FLAGS} -ffunction-sections -fdata-sections -fno-if-conversion -fno-if-conversion2 -DESPRESSO -D__WIIU__ -D__WUT__")

set(CMAKE_C_FLAGS_INIT   "${MKW_WIIU_COMMON_FLAGS}")
set(CMAKE_CXX_FLAGS_INIT "${MKW_WIIU_COMMON_FLAGS}")
set(CMAKE_ASM_FLAGS_INIT "${MKW_WIIU_COMMON_FLAGS}")

# Equivalent of -specs=wut.specs, without its getenv(DEVKITPRO). The arch flags reach the
# link line through CMAKE_<LANG>_FLAGS already. --entry=__rpl_start (rpl.specs) is only
# for .rpl libraries, not for an .rpx. The link script is wut.ld with one fix for images
# over 32 MB of code (see wiiu/wut_large.ld).
get_filename_component(MKW_WIIU_LINK_SCRIPT "${CMAKE_CURRENT_LIST_DIR}/../wiiu/wut_large.ld" ABSOLUTE)
set(MKW_WIIU_LINKER_FLAGS
    "-L${WUT_ROOT}/lib -L${MKW_WIIU_PORTLIBS}/lib -L${MKW_PPC_PORTLIBS}/lib \
-Wl,-T,\"${MKW_WIIU_LINK_SCRIPT}\" -Wl,--gc-sections -Wl,--emit-relocs -Wl,--no-eh-frame-hdr \
-Wl,-z,nocopyreloc")
set(CMAKE_EXE_LINKER_FLAGS_INIT "${MKW_WIIU_LINKER_FLAGS}")

# Linked after a target's own libraries, so -lcafeglsl and friends resolve against wut.
set(CMAKE_C_STANDARD_LIBRARIES   "-lwut -lm" CACHE STRING "" FORCE)
set(CMAKE_CXX_STANDARD_LIBRARIES "-lwut -lm" CACHE STRING "" FORCE)

set(CMAKE_C_STANDARD_INCLUDE_DIRECTORIES   "${WUT_ROOT}/include")
set(CMAKE_CXX_STANDARD_INCLUDE_DIRECTORIES "${WUT_ROOT}/include")

# --- Search paths: never pick up host libraries -----------------------------
set(CMAKE_FIND_ROOT_PATH
    "${MKW_WIIU_PORTLIBS}" "${MKW_PPC_PORTLIBS}" "${WUT_ROOT}" "${DEVKITPPC}/powerpc-eabi")
set(CMAKE_PREFIX_PATH "${MKW_WIIU_PORTLIBS}" "${MKW_PPC_PORTLIBS}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)

set(ENV{PKG_CONFIG_DIR} "")
set(ENV{PKG_CONFIG_LIBDIR} "${MKW_WIIU_PORTLIBS}/lib/pkgconfig:${MKW_PPC_PORTLIBS}/lib/pkgconfig")
set(ENV{PKG_CONFIG_SYSROOT_DIR} "")

# --- Packaging helpers ------------------------------------------------------
function(mkw_wiiu_create_rpx target)
    if(NOT MKW_WIIU_ELF2RPL)
        message(FATAL_ERROR "elf2rpl not found: install wut-tools")
    endif()
    # The Generic platform resets CMAKE_EXECUTABLE_SUFFIX, so name the .elf here.
    set_target_properties(${target} PROPERTIES SUFFIX ".elf")
    set(_rpx "$<TARGET_FILE_DIR:${target}>/$<TARGET_FILE_BASE_NAME:${target}>.rpx")
    if(MKW_WIIU_PYTHON)
        # Prebuilt libraries (libcafeglsl.a) contain conditional traps, which hang
        # the thread in Cemu even when they don't fire.
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND "${MKW_WIIU_PYTHON}" "${MKW_WIIU_NOP_TRAPS_SCRIPT}" "$<TARGET_FILE:${target}>"
            VERBATIM)
    else()
        message(WARNING "Python not found: conditional traps stay in ${target}, which can hang it in Cemu")
    endif()
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND "${MKW_WIIU_ELF2RPL}" "$<TARGET_FILE:${target}>" "${_rpx}"
        COMMENT "Converting ${target} to .rpx"
        VERBATIM)
    set_target_properties(${target} PROPERTIES MKW_WIIU_RPX "${_rpx}")
endfunction()

function(mkw_wiiu_create_wuhb target)
    cmake_parse_arguments(PARSE_ARGV 1 WUHB "" "NAME;SHORT_NAME;AUTHOR;ICON;TV_SPLASH;DRC_SPLASH;CONTENT" "")
    if(NOT MKW_WIIU_WUHBTOOL)
        message(FATAL_ERROR "wuhbtool not found: install wut-tools")
    endif()
    get_target_property(_rpx ${target} MKW_WIIU_RPX)
    if(NOT _rpx)
        mkw_wiiu_create_rpx(${target})
        get_target_property(_rpx ${target} MKW_WIIU_RPX)
    endif()
    set(_opts "")
    if(WUHB_NAME)
        list(APPEND _opts "--name=${WUHB_NAME}")
    endif()
    if(WUHB_SHORT_NAME)
        list(APPEND _opts "--short-name=${WUHB_SHORT_NAME}")
    endif()
    if(WUHB_AUTHOR)
        list(APPEND _opts "--author=${WUHB_AUTHOR}")
    endif()
    if(WUHB_ICON)
        list(APPEND _opts "--icon=${WUHB_ICON}")
    endif()
    if(WUHB_TV_SPLASH)
        list(APPEND _opts "--tv-image=${WUHB_TV_SPLASH}")
    endif()
    if(WUHB_DRC_SPLASH)
        list(APPEND _opts "--drc-image=${WUHB_DRC_SPLASH}")
    endif()
    if(WUHB_CONTENT)
        list(APPEND _opts "--content=${WUHB_CONTENT}")
    endif()
    set(_wuhb "$<TARGET_FILE_DIR:${target}>/$<TARGET_FILE_BASE_NAME:${target}>.wuhb")
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND "${MKW_WIIU_WUHBTOOL}" "${_rpx}" "${_wuhb}" ${_opts}
        COMMENT "Packaging ${target} as .wuhb"
        VERBATIM)
endfunction()
