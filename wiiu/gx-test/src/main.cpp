// gx-test: Aurora on GX2, end to end, without game code. See ../CMakeLists.txt.

#include "aurora_wiiu.hpp"
#include "gx2_backend.hpp"
#include "selftest.hpp"

#include <dolphin/gx.h>
#include <dolphin/vi.h>

#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <whb/log.h>
#include <whb/log_cafe.h>
#include <whb/log_udp.h>
#include <whb/proc.h>

#include <cmath>
#include <cstdint>

namespace {

void log_to_whb(AuroraLogLevel level, const char* module, const char* message, unsigned int length) {
  static constexpr const char* Levels[] = {"debug", "info", "warning", "error", "fatal"};
  const char* name = static_cast<unsigned>(level) < 5 ? Levels[level] : "?";
  WHBLogPrintf("[%s] [%s] %.*s", name, module, static_cast<int>(length), message);
}

GXColor hue(float t) {
  const auto channel = [t](float phase) {
    return static_cast<uint8_t>(127.5f + 127.5f * std::sin(t + phase));
  };
  return GXColor{channel(0.f), channel(2.094f), channel(4.189f), 255};
}

// A 64x64 checkerboard in GX's tiled RGB565 layout (4x4 texel tiles), big-endian like the
// guest's textures.
alignas(32) uint16_t g_texture[64 * 64];
GXTexObj g_texObj;

void make_texture() {
  for (uint32_t ty = 0; ty < 16; ++ty) {
    for (uint32_t tx = 0; tx < 16; ++tx) {
      for (uint32_t y = 0; y < 4; ++y) {
        for (uint32_t x = 0; x < 4; ++x) {
          const uint32_t px = tx * 4 + x, py = ty * 4 + y;
          const bool light = ((px / 8) + (py / 8)) % 2 == 0;
          g_texture[(ty * 16 + tx) * 16 + y * 4 + x] = light ? 0xFFFF : 0xFC00; // white / yellow
        }
      }
    }
  }
  GXInitTexObj(&g_texObj, g_texture, 64, 64, GX_TF_RGB565, GX_REPEAT, GX_REPEAT, GX_FALSE);
  GXInitTexObjLOD(&g_texObj, GX_NEAR, GX_NEAR, 0.f, 0.f, 0.f, GX_FALSE, GX_FALSE, GX_ANISO_1);
}

// A spinning triangle with vertex colours modulating a texture, through GX's vertex,
// transform, texgen and TEV paths, Aurora's shader generator and the pipeline cache.
void setup_triangle_state() {
  make_texture();
  GXLoadTexObj(&g_texObj, GX_TEXMAP0);
  GXClearVtxDesc();
  GXSetVtxDesc(GX_VA_POS, GX_DIRECT);
  GXSetVtxDesc(GX_VA_CLR0, GX_DIRECT);
  GXSetVtxDesc(GX_VA_TEX0, GX_DIRECT);
  GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
  GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0);
  GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_TEX0, GX_TEX_ST, GX_F32, 0);
  GXSetNumChans(1);
  GXSetChanCtrl(GX_COLOR0A0, GX_FALSE, GX_SRC_REG, GX_SRC_VTX, GX_LIGHT_NULL, GX_DF_NONE, GX_AF_NONE);
  GXSetNumTexGens(1);
  GXSetTexCoordGen(GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY);
  GXSetNumTevStages(1);
  GXSetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLOR0A0);
  GXSetTevOp(GX_TEVSTAGE0, GX_MODULATE);
  GXSetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
  GXSetCullMode(GX_CULL_NONE);

  // Orthographic: x in [-1, 1] across, y in [-1, 1] up, z in [0, 1] into the screen.
  float projection[4][4] = {
      {0.75f, 0.f, 0.f, 0.f},
      {0.f, 1.f, 0.f, 0.f},
      {0.f, 0.f, -1.f, -1.f},
      {0.f, 0.f, 0.f, 1.f},
  };
  GXSetProjection(projection, GX_ORTHOGRAPHIC);
  GXSetCurrentMtx(GX_PNMTX0);
}

void draw_triangle(float angle) {
  const float c = std::cos(angle), s = std::sin(angle);
  float model[3][4] = {
      {c, -s, 0.f, 0.f},
      {s, c, 0.f, 0.f},
      {0.f, 0.f, 1.f, -0.5f},
  };
  GXLoadPosMtxImm(model, GX_PNMTX0);
  GXBegin(GX_TRIANGLES, GX_VTXFMT0, 3);
  GXPosition3f32(0.f, 0.8f, 0.f);
  GXColor4u8(255, 64, 64, 255);
  GXTexCoord2f32(1.f, 0.f);
  GXPosition3f32(-0.7f, -0.5f, 0.f);
  GXColor4u8(64, 255, 64, 255);
  GXTexCoord2f32(0.f, 2.f);
  GXPosition3f32(0.7f, -0.5f, 0.f);
  GXColor4u8(64, 64, 255, 255);
  GXTexCoord2f32(2.f, 2.f);
  GXEnd();
}

alignas(32) uint8_t g_fifo[256 * 1024];
// Where the guest would keep its XFB; Aurora keys the display copy on it, nothing is written.
alignas(32) uint8_t g_xfb[640 * 480 * 2];

} // namespace

int main(int, char**) {
  WHBProcInit();
  WHBLogCafeInit();
  WHBLogUdpInit();
  WHBLogPrint("gx-test: starting");

  aurora::wiiu::Config config;
  config.logCallback = log_to_whb;
  if (!aurora::wiiu::initialize(config)) {
    WHBLogPrint("gx-test: FAIL: Aurora/GX2 did not initialise");
    while (WHBProcIsRunning()) {
      OSSleepTicks(OSMillisecondsToTicks(100));
    }
    WHBProcShutdown();
    return 1;
  }
  mkw::gx2::register_procui_callbacks();
  WHBLogPrintf("gx-test: GX2 self-test %s", run_gx2_selftest(3) ? "ran" : "FAILED");

  GXInit(g_fifo, sizeof(g_fifo));
  VIConfigure(&GXNtsc480IntDf);
  GXSetViewport(0.f, 0.f, 640.f, 480.f, 0.f, 1.f);
  GXSetScissor(0, 0, 640, 480);
  GXSetDispCopySrc(0, 0, 640, 480);
  GXSetDispCopyDst(640, 480);
  // RGBA EFB with colour and alpha updates on: a GXCopyDisp clear then covers the whole
  // target and becomes a render pass clear (GX2ClearColor), not a clear draw.
  GXSetPixelFmt(GX_PF_RGBA6_Z24, GX_ZC_LINEAR);
  GXSetColorUpdate(GX_TRUE);
  GXSetAlphaUpdate(GX_TRUE);
  GXSetZMode(GX_TRUE, GX_LEQUAL, GX_TRUE);
  setup_triangle_state();

  const OSTime start = OSGetSystemTime();
  OSTime lastReport = start;
  uint32_t frames = 0, skipped = 0;
  while (WHBProcIsRunning()) {
    if (!aurora::wiiu::begin_frame()) {
      ++skipped;
      continue;
    }
    const float seconds = static_cast<float>(OSTicksToMilliseconds(OSGetSystemTime() - start)) / 1000.f;
    draw_triangle(seconds);
    GXSetCopyClear(hue(seconds * 0.5f), GX_MAX_Z24);
    GXCopyDisp(g_xfb, GX_TRUE);
    GXFlush();
    aurora::wiiu::end_frame();
    ++frames;

    const OSTime now = OSGetSystemTime();
    if (now - lastReport >= static_cast<OSTime>(OSSecondsToTicks(2))) {
      const auto stats = mkw::gx2::stats();
      WHBLogPrintf("gx-test: %u frames (%u skipped), GX2: %llu submits, %llu presents, %llu render passes, "
                   "%llu draws",
                   frames, skipped, stats.submits, stats.presents, stats.renderPasses, stats.draws);
      lastReport = now;
    }
  }

  WHBLogPrint("gx-test: exiting");
  aurora::wiiu::shutdown();
  WHBLogUdpDeinit();
  WHBLogCafeDeinit();
  WHBProcShutdown();
  return 0;
}
