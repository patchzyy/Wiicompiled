// Wii U toolchain sanity check: logs via OSReport (Cemu log) and UDP (udplogserver),
// and compiles a small GLSL shader pair with CafeGLSL to time the runtime compiler.
#include <cafeglsl/CafeGLSLCompiler.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <whb/proc.h>
#include <whb/log.h>
#include <whb/log_cafe.h>
#include <whb/log_udp.h>

int main(int, char **) {
    WHBProcInit();
    WHBLogCafeInit();
    WHBLogUdpInit();
    WHBLogPrint("[wiicompiled-wiiu] hello from wut");

    static const char *vs =
        "#version 330\nlayout(location=0) in vec4 aPos;\nlayout(location=1) in vec4 aCol;\nout vec4 vCol;\n"
        "void main(){ gl_Position = aPos; vCol = aCol; }\n";
    static const char *ps =
        "#version 330\nin vec4 vCol;\nuniform vec4 uTint;\nlayout(location=0) out vec4 oCol;\n"
        "void main(){ oCol = vCol * uTint; }\n";
    OSTime t0 = OSGetSystemTime();
    InitGLSLCompiler();
    OSTime t1 = OSGetSystemTime();
    WHBLogPrintf("[wiicompiled-wiiu] CafeGLSL %s init in %d ms", GetGLSLCompilerVersion(), (int)OSTicksToMilliseconds(t1 - t0));
    static char log[1024];
    GX2VertexShader *v = nullptr; GX2PixelShader *f = nullptr;
    GX2ShaderMode mode = CompileShaderPair(vs, ps, GLSL_COMPILE_AUTO, &v, &f, log, sizeof(log), GLSL_COMPILER_FLAG_NONE);
    OSTime t2 = OSGetSystemTime();
    WHBLogPrintf("[wiicompiled-wiiu] compile pair: mode=%d vs=%p (%u B) ps=%p (%u B) in %d ms", (int)mode, v,
                 v ? v->size : 0, f, f ? f->size : 0, (int)OSTicksToMilliseconds(t2 - t1));
    if (log[0]) WHBLogPrintf("[wiicompiled-wiiu] log: %s", log);
    FreeShaders(v, f);
    DestroyGLSLCompiler();

    int frames = 0;
    while (WHBProcIsRunning()) {
        if (++frames % 60 == 0) WHBLogPrintf("[wiicompiled-wiiu] alive %d s", frames / 60);
        OSSleepTicks(OSMillisecondsToTicks(16));
    }
    WHBLogUdpDeinit();
    WHBLogCafeDeinit();
    WHBProcShutdown();
    return 0;
}
