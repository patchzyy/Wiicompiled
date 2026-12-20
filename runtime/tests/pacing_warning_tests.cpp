#include "pacing_warning.h"

int main() {
    using namespace std::chrono_literals;
    const std::chrono::steady_clock::time_point start{};
    settings_overlay::PacingWarning warning;
    if (!warning.Visible(240, 144, false, false, start)) return 1;
    if (!warning.Visible(240, 144, false, false, start + 59999ms)) return 1;
    if (warning.Visible(240, 144, false, false, start + 60s)) return 1;
    if (warning.Visible(240, 143.99, false, false, start + 2min)) return 1;
    if (!warning.Visible(360, 144, false, false, start + 2min)) return 1;
    if (warning.Visible(360, 144, true, false, start + 121s)) return 1;
    if (!warning.Visible(360, 144, false, false, start + 122s)) return 1;
    if (warning.Visible(360, 144, false, true, start + 123s)) return 1;
    if (warning.Visible(120, 119, false, false, start + 124s)) return 1;
    if (warning.Visible(120, 0, false, false, start + 125s)) return 1;
}
