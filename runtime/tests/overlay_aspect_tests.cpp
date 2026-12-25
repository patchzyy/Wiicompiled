#include "../src/hle/gx/gx_dynamic_aspect.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>

namespace {

int g_failures = 0;

void ExpectNear(const char* name, float actual, float expected, float eps = 1e-3f) {
    if (!(std::fabs(actual - expected) <= eps)) {
        std::fprintf(stderr, "FAIL %s: expected %.6f, got %.6f\n", name, expected, actual);
        ++g_failures;
    }
}

void MakeOrthoProjV(float projV[7], float top, float bottom, float left, float right) {
    projV[0] = 1.0f;
    projV[1] = 2.0f / (right - left);
    projV[2] = -(right + left) / (right - left);
    projV[3] = 2.0f / (top - bottom);
    projV[4] = -(top + bottom) / (top - bottom);
    projV[5] = -1.0f;
    projV[6] = 0.0f;
}

void ExpectBounds(const char* label, const MkwDynamicAspect::OverlayBounds& actual,
                  float left, float top, float right, float bottom, float eps = 1e-2f) {
    ExpectNear(label, actual.left, left, eps);
    ExpectNear(label, actual.top, top, eps);
    ExpectNear(label, actual.right, right, eps);
    ExpectNear(label, actual.bottom, bottom, eps);
}

void TestAspectBounds() {
    float projV[7]{};

    // Stock 16:9 top-left origin.
    MakeOrthoProjV(projV, 0.0f, 456.0f, 0.0f, 832.0f);
    ExpectBounds("16:9 top-left", MkwDynamicAspect::OrthoOverlayBounds(projV, 832.0f, 456.0f),
                 0.0f, 0.0f, 832.0f, 456.0f);

    // 21:9 ultrawide after resizing from a 16:9 scene (stale cached width = 832).
    const uint32_t width219 = MkwDynamicAspect::EggRecordWidth(832u, 2560u, 1080u);
    MakeOrthoProjV(projV, 0.0f, 456.0f, 0.0f, static_cast<float>(width219));
    ExpectBounds("21:9 resize", MkwDynamicAspect::OrthoOverlayBounds(projV, 832.0f, 456.0f),
                 0.0f, 0.0f, static_cast<float>(width219), 456.0f);

    // 16:10 Vert+ expansion (MacBook display): EGG expands vertically around H/2.
    const float v1610 = MkwDynamicAspect::VerticalExpansion(1440u, 900u);
    const float top1610 = -0.5f * (v1610 - 1.0f) * 456.0f;
    const float bot1610 = 456.0f + 0.5f * (v1610 - 1.0f) * 456.0f;
    MakeOrthoProjV(projV, top1610, bot1610, 0.0f, 832.0f);
    ExpectBounds("16:10 Vert+", MkwDynamicAspect::OrthoOverlayBounds(projV, 832.0f, 456.0f),
                 0.0f, top1610, 832.0f, bot1610);

    // 4:3 Vert+ expansion in 16:9 mode: [-76, 532].
    const float v43 = MkwDynamicAspect::VerticalExpansion(1024u, 768u);
    const float top43 = -0.5f * (v43 - 1.0f) * 456.0f;
    const float bot43 = 456.0f + 0.5f * (v43 - 1.0f) * 456.0f;
    MakeOrthoProjV(projV, top43, bot43, 0.0f, 832.0f);
    ExpectBounds("4:3 Vert+", MkwDynamicAspect::OrthoOverlayBounds(projV, 832.0f, 456.0f),
                 0.0f, -76.0f, 832.0f, 532.0f);

    // Bottom-left origin ordering is normalized to [min, max].
    MakeOrthoProjV(projV, 532.0f, -76.0f, 0.0f, 832.0f);
    ExpectBounds("bottom-left normalized", MkwDynamicAspect::OrthoOverlayBounds(projV, 832.0f, 456.0f),
                 0.0f, -76.0f, 832.0f, 532.0f);

    // Perspective / degenerate projections fall back to cached rect.
    projV[0] = 0.0f;
    ExpectBounds("perspective fallback", MkwDynamicAspect::OrthoOverlayBounds(projV, 832.0f, 456.0f),
                 0.0f, 0.0f, 832.0f, 456.0f);

    projV[0] = 1.0f;
    projV[1] = 0.0f;
    ExpectBounds("zero-scale fallback", MkwDynamicAspect::OrthoOverlayBounds(projV, 832.0f, 456.0f),
                 0.0f, 0.0f, 832.0f, 456.0f);

    projV[1] = std::numeric_limits<float>::quiet_NaN();
    ExpectBounds("nan fallback", MkwDynamicAspect::OrthoOverlayBounds(projV, 832.0f, 456.0f),
                 0.0f, 0.0f, 832.0f, 456.0f);
}

void TestAlphaByte() {
    if (MkwDynamicAspect::OverlayAlphaByte(-10.0f) != 0u ||
        MkwDynamicAspect::OverlayAlphaByte(0.0f) != 0u ||
        MkwDynamicAspect::OverlayAlphaByte(std::numeric_limits<float>::quiet_NaN()) != 0u ||
        MkwDynamicAspect::OverlayAlphaByte(127.9f) != 127u ||
        MkwDynamicAspect::OverlayAlphaByte(255.0f) != 255u ||
        MkwDynamicAspect::OverlayAlphaByte(999.0f) != 255u) {
        std::fprintf(stderr, "FAIL OverlayAlphaByte\n");
        ++g_failures;
    }
}

} // namespace

int main() {
    TestAspectBounds();
    TestAlphaByte();
    if (g_failures != 0) {
        return 1;
    }
    std::puts("overlay_aspect_tests: ok");
    return 0;
}
