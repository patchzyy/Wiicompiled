# Aurora on Wii U (phase 2 of the port).
#
# Aurora's GX frontend (the Dolphin GX API, FIFO, command processor and register state)
# and its gfx layer are compiled unchanged, against:
#   * compat/    - stand-ins for {fmt}, Abseil, Tracy, xxHash and Dawn's WebGPU headers;
#   * gx2/       - the GX2 implementation of that WebGPU subset (later steps).
# Aurora's SDL3 application layer is not built; the runtime drives Aurora through the
# Wii U platform layer instead.
#
# Defines:
#   aurora_wiiu_gx      - OBJECT library with Aurora's GX/gfx sources
#   MKW_AURORA_WIIU_INCLUDES / MKW_AURORA_WIIU_DEFINITIONS - for code including Aurora headers

if(NOT DEFINED MKW_AURORA_DIR)
    message(FATAL_ERROR "aurora_wiiu.cmake: set MKW_AURORA_DIR first")
endif()

set(MKW_AURORA_WIIU_DIR "${CMAKE_CURRENT_LIST_DIR}")
set(MKW_AURORA_WIIU_INCLUDES
    "${MKW_AURORA_WIIU_DIR}/compat"
    "${MKW_AURORA_DIR}/include")
set(MKW_AURORA_WIIU_DEFINITIONS AURORA TARGET_PC=1 AURORA_ENABLE_GX)

set(_mkw_aurora_lib "${MKW_AURORA_DIR}/lib")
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
    ${_mkw_aurora_lib}/gx/shader_info.cpp
    ${_mkw_aurora_lib}/gx/texture.cpp
    # gfx layer (WebGPU API, served by the GX2 backend)
    ${_mkw_aurora_lib}/gfx/clear.cpp
    ${_mkw_aurora_lib}/gfx/color_peek.cpp
    ${_mkw_aurora_lib}/gfx/depth_peek.cpp
    ${_mkw_aurora_lib}/gfx/encoding.cpp
    ${_mkw_aurora_lib}/gfx/frame.cpp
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
#   gx/shader.cpp           - WGSL generator; replaced by a GLSL generator for CafeGLSL
#   gfx/pipeline_cache.cpp  - async compile + SQLite persistence; replaced by a Wii U cache
#                             (CafeGLSL on a worker core, shader binaries on SD)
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
