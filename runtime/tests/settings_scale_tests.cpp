#include "settings_scale.h"

#include <cmath>
#include <cstdio>

int main() {
    using settings_overlay::MenuBarScale;
    using settings_overlay::SettingsScale;
    struct Case {
        float width, height, dpi, density, expected;
    };
    constexpr Case cases[] = {
        {1920, 1080, 1, 1, 1},
        {3840, 2160, 1, 1, 2},
        {2560, 1440, 1, 1, 4.0f / 3.0f},
        {1920, 1080, 1.5f, 1, 1.5f},
        {1920, 1080, 2, 2, 1},
        {1280, 720, 2, 1, 1280.0f / 760.0f},
        {800, 600, 1, 1, 1},
        {640, 480, 1, 1, 1},
        {0, 0, 0, 0, 1},
        {1920, 1080, 1, 1, 1},
    };
    for (const auto& c : cases) {
        const float actual = SettingsScale(c.width, c.height, c.dpi, c.density);
        if (std::abs(actual - c.expected) > 0.001f) {
            std::fprintf(stderr, "%.0fx%.0f at %g/%g got %g, expected %g\n",
                         c.width, c.height, c.dpi, c.density, actual, c.expected);
            return 1;
        }
    }
    if (MenuBarScale(640) >= 1 || MenuBarScale(800) != 1 || MenuBarScale(3840) != 1) return 1;
    return 0;
}
