#include "../src/hle/gx/gx_dynamic_aspect.h"

#include <cmath>
#include <cstdio>

namespace {

int g_failures = 0;

void ExpectNear(const char* name, float actual, float expected, float eps = 1e-3f) {
    if (!(std::fabs(actual - expected) <= eps)) {
        std::fprintf(stderr, "FAIL %s: expected %.6f, got %.6f\n", name, expected, actual);
        ++g_failures;
    }
}

void MakeOrthoProjV(float (&projV)[7], float top, float bottom, float left, float right) {
    projV[0] = 1.0f;
    projV[1] = 2.0f / (right - left);
    projV[2] = -(right + left) / (right - left);
    projV[3] = 2.0f / (top - bottom);
    projV[4] = -(top + bottom) / (top - bottom);
    projV[5] = -1.0f;
    projV[6] = 0.0f;
}

// a quad from (0, 0) to the cached size has to reach the top-left edges and at least the bottom-right ones
void ExpectCovered(const char* label, float top, float bottom, float width, float cachedWidth) {
    float projV[7]{};
    MakeOrthoProjV(projV, top, bottom, 0.0f, width);
    const auto mtx = MkwDynamicAspect::OverlayCanvasMatrix(projV);
    ExpectNear(label, mtx[3], 0.0f);
    ExpectNear(label, mtx[7], top, 1e-2f);
    ExpectNear(label, mtx[5] * 456.0f + mtx[7], bottom, 1e-2f);
    if (mtx[0] * cachedWidth + mtx[3] < width - 1e-2f) {
        std::fprintf(stderr, "FAIL %s: right edge not covered\n", label);
        ++g_failures;
    }
}

void ExpectIdentity(const char* label, const float (&projV)[7]) {
    const auto mtx = MkwDynamicAspect::OverlayCanvasMatrix(projV);
    for (int i = 0; i < 12; ++i) {
        ExpectNear(label, mtx[i], i % 5 == 0 ? 1.0f : 0.0f);
    }
}

void TestCoverage() {
    const auto wide = static_cast<float>(MkwDynamicAspect::EggRecordWidth(832u, 2560u, 1080u));
    ExpectCovered("21:9", 0.0f, 456.0f, wide, wide);
    ExpectCovered("16:9 resized to 21:9", 0.0f, 456.0f, wide, 832.0f);
    ExpectCovered("21:9 resized to 16:9", 0.0f, 456.0f, 832.0f, wide);

    // narrower than 16:9 grows the canvas around its vertical middle
    const float grow1610 = 0.5f * (MkwDynamicAspect::VerticalExpansion(1440u, 900u) - 1.0f) * 456.0f;
    ExpectCovered("16:10", -grow1610, 456.0f + grow1610, 832.0f, 832.0f);
    ExpectCovered("21:9 resized to 16:10", -grow1610, 456.0f + grow1610, 832.0f, wide);
    ExpectCovered("4:3", -76.0f, 532.0f, 832.0f, 832.0f);
}

void TestFallback() {
    float projV[7]{};
    MakeOrthoProjV(projV, 0.0f, 456.0f, 0.0f, 832.0f);
    projV[0] = 0.0f;
    ExpectIdentity("perspective", projV);
    projV[0] = 1.0f;
    projV[1] = 0.0f;
    ExpectIdentity("zero scale", projV);
}

} // namespace

int main() {
    TestCoverage();
    TestFallback();
    if (g_failures != 0) {
        return 1;
    }
    std::puts("overlay_aspect_tests: ok");
    return 0;
}
