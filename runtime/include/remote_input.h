#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <initializer_list>
#include <cstdint>

namespace Wiimote {

enum class Extension { None, Nunchuk, Classic };

struct RemoteInput {
    uint16_t buttons{};
    std::array<uint8_t, 3> accel{128, 128, 154};
    std::array<uint8_t, 6> extension{};
    std::array<uint8_t, 12> ir{};
};

// values are unsigned magnitudes, including each half of a stick
template<class Read>
RemoteInput MapRemoteInput(Extension extension, Read value, bool pointer, uint64_t nowUs) {
    RemoteInput out;
    auto down = [&](const char* key) { return value(key) > 0.5f; };
    auto bits = [&](std::initializer_list<const char*> names) {
        uint8_t byte = 0;
        unsigned bit = 1;
        for (auto name : names) {
            if (name && down(name)) byte |= bit;
            bit <<= 1;
        }
        return byte;
    };
    out.buttons = (bits({"left", "right", "down", "up", "plus"}) << 8) |
        bits({"2", "1", "b", "a", "minus", nullptr, nullptr, "home"});

    auto sample = [](float v) { return static_cast<uint8_t>(std::clamp(std::lround(v), 0L, 255L)); };
    const float shake = (nowUs / 50000) % 2 ? 80.f : -80.f;
    const float x = value("tilt_right") - value("tilt_left");
    const float y = value("tilt_up") - value("tilt_down");
    const float z = std::sqrt(std::max(0.f, 1.f - x*x - y*y));
    out.accel = {sample(128 + 26*x + 65*(value("swing_right") - value("swing_left"))),
                 sample(128 + 26*y + 65*(value("swing_forward") - value("swing_back"))),
                 sample(128 + 26*z + 65*(value("swing_up") - value("swing_down")) + shake*value("shake"))};

    out.ir.fill(0xff);
    if (pointer) {
        // two sensor bar lights in the remote camera's mirrored view
        const bool center = down("point_center");
        const int px = center ? 512 : 512 + std::lround(410*(value("point_left") - value("point_right")));
        const int py = center ? 384 : 384 + std::lround(350*(value("point_up") - value("point_down")));
        for (int i = 0; i < 2; ++i) {
            const int light = px + (i ? 84 : -84);
            out.ir[i*3] = static_cast<uint8_t>(light);
            out.ir[i*3+1] = static_cast<uint8_t>(py);
            out.ir[i*3+2] = static_cast<uint8_t>(((py >> 8) << 6) | ((light >> 8) << 4) | 3);
        }
    }

    auto stick = [&](const char* positive, const char* negative) {
        return sample(128 + 100*(value(positive) - value(negative)));
    };
    auto& data = out.extension;
    if (extension == Extension::Nunchuk) {
        data = {stick("nunchuk_right", "nunchuk_left"), stick("nunchuk_up", "nunchuk_down"),
                128, 128, sample(154 + shake*value("nunchuk_shake")),
                static_cast<uint8_t>(3 ^ bits({"nunchuk_z", "nunchuk_c"}))};
    } else if (extension == Extension::Classic) {
        const auto rx = stick("classic_rxright", "classic_rxleft") >> 3;
        const auto lt = sample(255*value("classic_l")) >> 3;
        data[0] = (stick("classic_lxright", "classic_lxleft") >> 2) | ((rx >> 3) << 6);
        data[1] = (stick("classic_lyup", "classic_lydown") >> 2) | (((rx >> 1) & 3) << 6);
        data[2] = (stick("classic_ryup", "classic_rydown") >> 3) | ((lt >> 3) << 5) | ((rx & 1) << 7);
        data[3] = ((lt & 7) << 5) | (sample(255*value("classic_r")) >> 3);
        data[4] = ~bits({nullptr, "classic_r", "classic_plus", "classic_home", "classic_minus",
                         "classic_l", "classic_down", "classic_right"});
        data[5] = ~bits({"classic_up", "classic_left", "classic_zr", "classic_x", "classic_a",
                         "classic_y", "classic_b", "classic_zl"});
    }
    return out;
}

} // namespace Wiimote
