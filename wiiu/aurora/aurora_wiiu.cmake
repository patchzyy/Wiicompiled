# Aurora on Wii U (phase 2 of the port).
#
# Aurora's GX frontend (the Dolphin GX API, FIFO, command processor and register state)
# and its gfx layer are compiled unchanged, against:
#   * compat/    - stand-ins for {fmt}, Abseil, Tracy, xxHash and Dawn's WebGPU headers;
#   * gx2/       - the GX2 implementation of that WebGPU subset;
#   * platform/  - Aurora's application layer on Wii U, in place of SDL3.
# Aurora's SDL3 application layer is not built; the runtime drives Aurora through the
# Wii U platform layer instead.
#
# Defines:
#   aurora_wiiu_gx      - OBJECT library with Aurora's GX/gfx sources
#   aurora_wiiu_backend - OBJECT library with the GX2 backend (gx2/) and the Wii U
#                         platform layer (platform/: frame lifecycle, window, threads)
#   MKW_AURORA_WIIU_INCLUDES / MKW_AURORA_WIIU_DEFINITIONS - for code including Aurora headers
#   MKW_AURORA_WIIU_LIBRARIES - what an executable with these objects links (CafeGLSL)

if(NOT DEFINED MKW_AURORA_DIR)
    message(FATAL_ERROR "aurora_wiiu.cmake: set MKW_AURORA_DIR first")
endif()

set(MKW_AURORA_WIIU_DIR "${CMAKE_CURRENT_LIST_DIR}")
set(MKW_AURORA_WIIU_INCLUDES
    "${MKW_AURORA_WIIU_DIR}/compat"
    "${MKW_AURORA_DIR}/include")
# Aurora names one of its GX extensions GX2SetPolygonOffset, which is also a real GX2
# function in libgx2; renamed here so both can be linked.
set(MKW_AURORA_WIIU_DEFINITIONS AURORA TARGET_PC=1 AURORA_ENABLE_GX
    GX2SetPolygonOffset=AuroraGX2SetPolygonOffset)

# --- Aurora's lib/ for a big-endian host ------------------------------------------------
# Aurora assumes a little-endian host in a few places: it byte-swaps unconditionally when
# it writes the GX FIFO and when it decodes big-endian texture data, so on the Wii U those
# swaps turn correct data around. The aurora-main submodule stays untouched: its lib/ is
# copied into the build tree, and in the files below those swaps become mkw_be_swap(),
# which swaps on little-endian hosts only. Reading data whose endianness is tagged
# (read_bits) already compares against std::endian::native and is left alone.
set(MKW_AURORA_WIIU_LIB "${CMAKE_BINARY_DIR}/aurora-wiiu/lib")
set(_mkw_be_files gx/fifo.hpp gx/fifo.cpp gx/texture.cpp gfx/texture_convert.cpp)
set(_mkw_cmpr_files gfx/texture_convert.hpp)
file(GLOB_RECURSE _mkw_aurora_lib_files RELATIVE "${MKW_AURORA_DIR}/lib" "${MKW_AURORA_DIR}/lib/*")
foreach(_file IN LISTS _mkw_aurora_lib_files)
    set(_src "${MKW_AURORA_DIR}/lib/${_file}")
    set(_dst "${MKW_AURORA_WIIU_LIB}/${_file}")
    list(FIND _mkw_be_files "${_file}" _be_index)
    list(FIND _mkw_cmpr_files "${_file}" _cmpr_index)
    if(_file STREQUAL "internal.hpp" OR _file STREQUAL "gfx/tex_copy_conv.cpp" OR _file STREQUAL "gfx/resources.hpp"
       OR _file STREQUAL "gx/texture.hpp" OR _file STREQUAL "gx/shader.cpp"
       OR NOT _be_index EQUAL -1 OR NOT _cmpr_index EQUAL -1)
        file(READ "${_src}" _content)
        if(_file STREQUAL "gfx/resources.hpp")
            # Aurora sizes its per-frame buffers for PC games; with six staging copies they took
            # 380 MiB of the Wii U's 1 GiB, and the game ran out of memory in races. Mario Kart Wii
            # peaked at 4 MiB of uniforms (loading a race) and 8 MiB of texture uploads in a frame
            # (larger uploads go through an overflow buffer of their own).
            string(REPLACE "\r\n" "\n" _content "${_content}")
            foreach(_pair "UniformBufferSize = 25165824@UniformBufferSize = 8388608"
                          "VertexBufferSize = 5242880@VertexBufferSize = 3145728"
                          "StorageBufferSize = 8388608@StorageBufferSize = 3145728"
                          "TextureUploadSize = 25165824@TextureUploadSize = 8388608")
                string(REPLACE "@" ";" _pair "${_pair}")
                list(GET _pair 0 _old)
                list(GET _pair 1 _new)
                string(FIND "${_content}" "${_old}" _at)
                if(_at EQUAL -1)
                    message(FATAL_ERROR "aurora_wiiu.cmake: ${_old} not found in lib/${_file}; update the patch")
                endif()
                string(REPLACE "${_old}" "${_new}" _content "${_content}")
            endforeach()
        elseif(_file STREQUAL "gx/texture.hpp")
            # Textures decoded by content stay cached up to this budget after their last use;
            # 128 MiB suits a PC, not the Wii U's share of 1 GiB.
            string(REPLACE "\r\n" "\n" _content "${_content}")
            set(_budget_old "ContentCacheBudgetBytes = 128ull * 1024ull * 1024ull;")
            string(FIND "${_content}" "${_budget_old}" _at)
            if(_at EQUAL -1)
                message(FATAL_ERROR "aurora_wiiu.cmake: ContentCacheBudgetBytes in lib/${_file} changed; update the patch")
            endif()
            string(REPLACE "${_budget_old}" "ContentCacheBudgetBytes = 24ull * 1024ull * 1024ull;" _content "${_content}")
            # Texture objects keep their texture alive for this many frames after their last
            # use. A movie initialises a new texture object for every frame, so 600 frames held
            # about a gigabyte of movie frames; the content cache above still catches reuse.
            set(_idle_old "ObjectCacheIdleFrames = 600;")
            string(FIND "${_content}" "${_idle_old}" _at)
            if(_at EQUAL -1)
                message(FATAL_ERROR "aurora_wiiu.cmake: ObjectCacheIdleFrames in lib/${_file} changed; update the patch")
            endif()
            string(REPLACE "${_idle_old}" "ObjectCacheIdleFrames = 16;" _content "${_content}")
        elseif(_file STREQUAL "gx/shader.cpp")
            # The console's GPU hung on the GX lighting loop (a dynamic ubuf.lights[i] index in a
            # loop) for some light masks; Cemu did not. The lights are unrolled instead, each with
            # a constant index. The snippets are in wiiu/aurora/patches/.
            string(REPLACE "\r\n" "\n" _content "${_content}")
            set(_patches "${CMAKE_CURRENT_LIST_DIR}/patches")
            file(READ "${_patches}/light_loop_old.txt" _loop_old)
            file(READ "${_patches}/light_loop_new.txt" _loop_new)
            file(READ "${_patches}/light_builder.txt" _builder)
            string(REPLACE "\r\n" "\n" _loop_old "${_loop_old}")
            string(REPLACE "\r\n" "\n" _loop_new "${_loop_new}")
            string(REPLACE "\r\n" "\n" _builder "${_builder}")
            set(_args_old "alpha ? \"a\"sv : \"\"sv, intType, intZero, intMax, matSrc, outputTarget, outputValue);")
            foreach(_old IN ITEMS "${_loop_old}" "${_args_old}")
                string(FIND "${_content}" "${_old}" _at)
                if(_at EQUAL -1)
                    message(FATAL_ERROR "aurora_wiiu.cmake: the lighting loop in lib/${_file} changed; update the patch")
                endif()
            endforeach()
            # The builder goes right before the return statement that formats the loop.
            string(FIND "${_content}" "${_loop_old}" _loop_at)
            string(SUBSTRING "${_content}" 0 ${_loop_at} _head)
            string(FIND "${_head}" "  return fmt::format(" _return_at REVERSE)
            string(SUBSTRING "${_content}" 0 ${_return_at} _before)
            string(SUBSTRING "${_content}" ${_return_at} -1 _after)
            set(_content "${_before}${_builder}${_after}")
            string(REPLACE "${_loop_old}" "${_loop_new}" _content "${_content}")
            string(REPLACE "${_args_old}"
                "alpha ? \"a\"sv : \"\"sv, intType, intZero, intMax, matSrc, outputTarget, outputValue, lightLoop);"
                _content "${_content}")
        elseif(_file STREQUAL "gfx/texture_convert.hpp")
            # CMPR becomes BC1 when the device samples BC1 (compat/cmpr_bc1.hpp).
            string(REPLACE "\r\n" "\n" _content "${_content}")
            set(_cmpr_old "  case GX_TF_BC1_PC:\n    return uses_direct_texture_upload(gxFormat)")
            string(FIND "${_content}" "${_cmpr_old}" _at)
            if(_at EQUAL -1)
                message(FATAL_ERROR "aurora_wiiu.cmake: to_wgpu in lib/${_file} changed; update the patch")
            endif()
            string(REPLACE "${_cmpr_old}"
                "  case GX_TF_CMPR:\n    return webgpu::g_bcTexturesSupported ? wgpu::TextureFormat::BC1RGBAUnorm : wgpu::TextureFormat::RGBA8Unorm;\n${_cmpr_old}"
                _content "${_content}")
        elseif(_file STREQUAL "gfx/tex_copy_conv.cpp")
            # The EFB copy shader returns early from inside a branch on a uniform. Compiled for
            # Latte, that shader gave the display copy a red channel mixed with blue (Mario's
            # blue overalls turned purple); the same code without the early return is correct.
            string(REPLACE "\r\n" "\n" _content "${_content}")
            set(_copy_old "    if (ubuf.copy_filter.w == 0.0) {\n        return apply_opaque_alpha(current);\n    }\n\n    let pixel_size")
            set(_copy_ret_old "    return apply_opaque_alpha(vec4f(filtered_rgb / 255.0, current.a));\n}")
            string(FIND "${_content}" "${_copy_old}" _at)
            string(FIND "${_content}" "${_copy_ret_old}" _at_ret)
            if(_at EQUAL -1 OR _at_ret EQUAL -1)
                message(FATAL_ERROR "aurora_wiiu.cmake: sample_efb in lib/${_file} changed; update the patch")
            endif()
            string(REPLACE "${_copy_old}"
                "    var result = current;\n    if (ubuf.copy_filter.w != 0.0) {\n    let pixel_size"
                _content "${_content}")
            string(REPLACE "${_copy_ret_old}"
                "    result = vec4f(filtered_rgb / 255.0, current.a);\n    }\n    return apply_opaque_alpha(result);\n}"
                _content "${_content}")
        elseif(_file STREQUAL "internal.hpp")
            set(_anchor "template <typename T>\n  requires(std::is_trivially_copyable_v<T>)\nALWAYS_INLINE T unaligned_load")
            string(REPLACE "\r\n" "\n" _content "${_content}")
            string(FIND "${_content}" "${_anchor}" _at)
            if(_at EQUAL -1)
                message(FATAL_ERROR "aurora_wiiu.cmake: cannot place mkw_be_swap in lib/internal.hpp")
            endif()
            string(REPLACE "${_anchor}"
                "// Wii U build: converts between the host and big endian (identity on big-endian hosts).\ntemplate <typename T>\nALWAYS_INLINE constexpr T mkw_be_swap(T val) noexcept {\n  if constexpr (std::endian::native == std::endian::big) {\n    return val;\n  } else {\n    return bswap(val);\n  }\n}\n\n${_anchor}"
                _content "${_content}")
        else()
            string(FIND "${_content}" "bswap(" _at)
            if(_at EQUAL -1)
                message(FATAL_ERROR "aurora_wiiu.cmake: no bswap() left to patch in lib/${_file}")
            endif()
            string(REPLACE "bswap(" "mkw_be_swap(" _content "${_content}")
            if(_file STREQUAL "gfx/texture_convert.cpp")
                set(_cmpr_case "  case GX_TF_CMPR:\n    converted = BuildRGBA8FromCMPR(width, height, mips, data);")
                string(FIND "${_content}" "${_cmpr_case}" _at)
                if(_at EQUAL -1)
                    message(FATAL_ERROR "aurora_wiiu.cmake: CMPR case in lib/${_file} changed; update the patch")
                endif()
                string(REPLACE "${_cmpr_case}"
                    "  case GX_TF_CMPR:\n    if (webgpu::g_bcTexturesSupported) {\n      converted = ByteBuffer{mkw::cmpr::bc1_size(width, height, mips)};\n      mkw::cmpr::cmpr_to_bc1(converted.data(), data.data(), data.size(), width, height, mips);\n      break;\n    }\n    converted = BuildRGBA8FromCMPR(width, height, mips, data);"
                    _content "${_content}")
                string(REPLACE "#include \"texture_convert.hpp\"" "#include \"texture_convert.hpp\"\n#include <cmpr_bc1.hpp>" _content "${_content}")
                # IA8 texels (and IA8 palettes) are an alpha byte followed by an intensity
                # byte; the decoder reads them as a host-endian u16, which only gives the
                # intensity in the high byte on a little-endian host.
                set(_ia8_old "const uint8_t intensity = in[x] >> 8;")
                set(_ia8_alpha_old "target[x].a = in[x] & 0xff;")
                string(FIND "${_content}" "${_ia8_old}" _at)
                string(FIND "${_content}" "${_ia8_alpha_old}" _at_alpha)
                if(_at EQUAL -1 OR _at_alpha EQUAL -1)
                    message(FATAL_ERROR "aurora_wiiu.cmake: IA8 decoder in lib/${_file} changed; update the patch")
                endif()
                string(REPLACE "${_ia8_old}" "const uint8_t intensity = mkw_be_swap(in[x]) & 0xff;"
                    _content "${_content}")
                string(REPLACE "${_ia8_alpha_old}" "target[x].a = mkw_be_swap(in[x]) >> 8;"
                    _content "${_content}")
            endif()
        endif()
        # Through a staging file, so an unchanged result keeps its timestamp.
        file(WRITE "${CMAKE_BINARY_DIR}/aurora-wiiu/staging" "${_content}")
        configure_file("${CMAKE_BINARY_DIR}/aurora-wiiu/staging" "${_dst}" COPYONLY)
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_src}")
    else()
        configure_file("${_src}" "${_dst}" COPYONLY)
    endif()
endforeach()
set(_mkw_aurora_lib "${MKW_AURORA_WIIU_LIB}")
set(MKW_AURORA_WIIU_GX_SOURCES
    # Dolphin GX API
    ${_mkw_aurora_lib}/dolphin/gx/GXBump.cpp
    ${_mkw_aurora_lib}/dolphin/gx/GXCull.cpp
    ${_mkw_aurora_lib}/dolphin/gx/GXCpu2Efb.cpp
    ${_mkw_aurora_lib}/dolphin/gx/GXDispList.cpp
    ${_mkw_aurora_lib}/dolphin/gx/GXDraw.cpp
    ${_mkw_aurora_lib}/dolphin/gx/GXExtra.cpp
    ${_mkw_aurora_lib}/dolphin/gx/GXFifo.cpp
    ${_mkw_aurora_lib}/dolphin/gx/GXFrameBuffer.cpp
    ${_mkw_aurora_lib}/dolphin/gx/GXGeometry.cpp
    ${_mkw_aurora_lib}/dolphin/gx/GXGet.cpp
    ${_mkw_aurora_lib}/dolphin/gx/GXLighting.cpp
    ${_mkw_aurora_lib}/dolphin/gx/GXManage.cpp
    ${_mkw_aurora_lib}/dolphin/gx/GXPerf.cpp
    ${_mkw_aurora_lib}/dolphin/gx/GXPixel.cpp
    ${_mkw_aurora_lib}/dolphin/gx/GXTev.cpp
    ${_mkw_aurora_lib}/dolphin/gx/GXTexture.cpp
    ${_mkw_aurora_lib}/dolphin/gx/GXTransform.cpp
    ${_mkw_aurora_lib}/dolphin/gx/GXVert.cpp
    ${_mkw_aurora_lib}/dolphin/gx/GXAurora.cpp
    # Dolphin VI (render mode -> frame buffer size)
    ${_mkw_aurora_lib}/dolphin/vi/vi.cpp
    # Logging
    ${_mkw_aurora_lib}/logging.cpp
    # GX state, FIFO and command processor
    ${_mkw_aurora_lib}/gx/attr_fmt.cpp
    ${_mkw_aurora_lib}/gx/command_processor.cpp
    ${_mkw_aurora_lib}/gx/dl.cpp
    ${_mkw_aurora_lib}/gx/fifo.cpp
    ${_mkw_aurora_lib}/gx/frame_interpolation.cpp
    ${_mkw_aurora_lib}/gx/gx.cpp
    ${_mkw_aurora_lib}/gx/pipeline.cpp
    ${_mkw_aurora_lib}/gx/readback.cpp
    ${_mkw_aurora_lib}/gx/regs.cpp
    ${_mkw_aurora_lib}/gx/shader.cpp
    ${_mkw_aurora_lib}/gx/shader_info.cpp
    ${_mkw_aurora_lib}/gx/texture.cpp
    # gfx layer (WebGPU API, served by the GX2 backend)
    ${_mkw_aurora_lib}/gfx/clear.cpp
    ${_mkw_aurora_lib}/gfx/color_peek.cpp
    ${_mkw_aurora_lib}/gfx/depth_peek.cpp
    ${_mkw_aurora_lib}/gfx/encoding.cpp
    ${_mkw_aurora_lib}/gfx/frame.cpp
    ${_mkw_aurora_lib}/gfx/presentation.cpp
    ${_mkw_aurora_lib}/gfx/readback/copy_pack.cpp
    ${_mkw_aurora_lib}/gfx/readback/efb_gather.cpp
    ${_mkw_aurora_lib}/gfx/readback/gpu.cpp
    ${_mkw_aurora_lib}/gfx/readback/readback.cpp
    ${_mkw_aurora_lib}/gfx/recording.cpp
    ${_mkw_aurora_lib}/gfx/render_worker.cpp
    ${_mkw_aurora_lib}/gfx/resource_cache.cpp
    ${_mkw_aurora_lib}/gfx/tex_copy_conv.cpp
    ${_mkw_aurora_lib}/gfx/tex_palette_conv.cpp
    ${_mkw_aurora_lib}/gfx/texture.cpp
    ${_mkw_aurora_lib}/gfx/texture_convert.cpp
    ${_mkw_aurora_lib}/gfx/texture_format.cpp
)
# Not built on Wii U:
#   gfx/pipeline_cache.cpp  - async compile + SQLite persistence; replaced by a synchronous Wii U cache
#                             (platform/pipeline_cache_wiiu.cpp)
#   gfx/png_io, dds_io, texture_replacement - texture packs (libpng), not in scope yet

add_library(aurora_wiiu_gx OBJECT EXCLUDE_FROM_ALL ${MKW_AURORA_WIIU_GX_SOURCES})
target_include_directories(aurora_wiiu_gx BEFORE PRIVATE ${MKW_AURORA_WIIU_INCLUDES})
target_compile_definitions(aurora_wiiu_gx PRIVATE ${MKW_AURORA_WIIU_DEFINITIONS}
    # Cafe OS cannot link native TLS (see runtime/include/platform/thread_local.h), and
    # Aurora's sources are not ours to restructure, so its three thread-locals become
    # process-wide statics here. Each is safe as one:
    #   gx::g_interpolationEncodeSlot - only the render path writes it, and frame
    #                                   interpolation is off on Wii U;
    #   color_peek sCurrent           - set and read within one readback callback;
    #   GXExtra sGxProducerThread     - set by the GX worker. Shared, it would also let
    #                                   any other thread emit destructions straight into
    #                                   the FIFO, but on Wii U only the guest (main) thread
    #                                   and the GX worker destroy GX resources, and both
    #                                   already take that path.
    thread_local=)
target_compile_features(aurora_wiiu_gx PRIVATE cxx_std_23)
# Same as the desktop build of Aurora (see runtime/CMakeLists.txt), minus -ffast-math's
# finite-math part for frame_interpolation.cpp, which this file list keeps on the safe side.
target_compile_options(aurora_wiiu_gx PRIVATE -O2 -w)
set_source_files_properties("${_mkw_aurora_lib}/gx/frame_interpolation.cpp"
    PROPERTIES COMPILE_OPTIONS "-fno-finite-math-only")

# The GX2 backend and the platform layer: our code, so warnings stay on.
add_library(aurora_wiiu_backend OBJECT EXCLUDE_FROM_ALL
    ${MKW_AURORA_WIIU_DIR}/gx2/gx2_commands.cpp
    ${MKW_AURORA_WIIU_DIR}/gx2/gx2_objects.cpp
    ${MKW_AURORA_WIIU_DIR}/gx2/gx2_pipeline.cpp
    ${MKW_AURORA_WIIU_DIR}/gx2/gx2_system.cpp
    ${MKW_AURORA_WIIU_DIR}/gx2/wgsl_glsl.cpp
    ${MKW_AURORA_WIIU_DIR}/platform/aurora_api_wiiu.cpp
    ${MKW_AURORA_WIIU_DIR}/platform/aurora_wiiu.cpp
    ${MKW_AURORA_WIIU_DIR}/platform/pad_wiiu.cpp
    ${MKW_AURORA_WIIU_DIR}/platform/pipeline_cache_wiiu.cpp
    ${MKW_AURORA_WIIU_DIR}/platform/platform_wiiu.cpp
    ${MKW_AURORA_WIIU_DIR}/platform/webgpu_wiiu.cpp)
target_include_directories(aurora_wiiu_backend BEFORE PRIVATE ${MKW_AURORA_WIIU_INCLUDES} "${_mkw_aurora_lib}")
# thread_local= as for aurora_wiiu_gx: Aurora's headers declare the same variables.
target_compile_definitions(aurora_wiiu_backend PRIVATE ${MKW_AURORA_WIIU_DEFINITIONS} thread_local=)
# Writes every shader to sd:/wiicompiled_shaders and reads lab.vert/lab.frag overrides there.
option(MKW_GX2_DUMP_SHADERS "Dump GX2 shaders to the SD card (debugging)" OFF)
if(MKW_GX2_DUMP_SHADERS)
    target_compile_definitions(aurora_wiiu_backend PRIVATE MKW_GX2_DUMP_SHADERS)
endif()
# The backend compiles shaders at run time with CafeGLSL (Mesa's r600 compiler for Latte).
find_package(cafeglsl CONFIG REQUIRED)
target_link_libraries(aurora_wiiu_backend PRIVATE cafeglsl::cafeglsl)
set(MKW_AURORA_WIIU_LIBRARIES cafeglsl::cafeglsl)
target_compile_features(aurora_wiiu_backend PRIVATE cxx_std_23)
target_compile_options(aurora_wiiu_backend PRIVATE -O2 -Wall -Wno-unused-function)
