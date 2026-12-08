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
  WHBLogPrintf("gx-test: GX2 self-test %s", run_gx2_selftest(15) ? "ran" : "FAILED");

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

  const OSTime start = OSGetSystemTime();
  OSTime lastReport = start;
  uint32_t frames = 0, skipped = 0;
  while (WHBProcIsRunning()) {
    if (!aurora::wiiu::begin_frame()) {
      ++skipped;
      continue;
    }
    const float seconds = static_cast<float>(OSTicksToMilliseconds(OSGetSystemTime() - start)) / 1000.f;
    GXSetCopyClear(hue(seconds * 1.5f), GX_MAX_Z24);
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
