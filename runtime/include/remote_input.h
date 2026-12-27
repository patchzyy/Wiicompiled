#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <initializer_list>
#include <cstdint>

namespace Wiimote {

enum class Extension { None, Nunchuk, Classic };

// the nunchuk measures 51 counts per g, the remote measures 26
inline constexpr uint8_t kNunchukOneG = 0xB3;

struct IrPointer {
    int16_t x = -1, y = -1;

    // screen edges are -1 and 1, only x is mirrored by the ir camera
    static IrPointer FromScreen(float x, float y) {
        // keep both lights inside kpad's 0.05 tracking margin at the edges
        return {static_cast<int16_t>(512 - std::lround(400 * x)),
                static_cast<int16_t>(384 + std::lround(350 * y))};
    }

    static IrPointer FromSurface(float x, float y, uint32_t width, uint32_t height, float aspect);
};

struct RemoteInput {
    uint16_t buttons{};
    std::array<uint16_t, 3> accel{512, 512, 616}; // ten-bit samples
    std::array<uint8_t, 6> extension{};
    IrPointer pointer;
    // classic formats 2 and 3 keep the full stick and trigger precision
    std::array<uint8_t, 7> classicAnalog{};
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
    auto sample10 = [](float v) { return static_cast<uint16_t>(std::clamp(std::lround(4*v), 0L, 1023L)); };
    const float shake = (nowUs / 50000) % 2 ? 80.f : -80.f;
    float x = value("tilt_right") - value("tilt_left");
    float y = value("tilt_up") - value("tilt_down");
    const float radiusSquared = x*x + y*y;
    if (radiusSquared > 1.f) {
        const float scale = 1.f / std::sqrt(radiusSquared);
        x *= scale;
        y *= scale;
    }
    const float z = std::sqrt(std::max(0.f, 1.f - radiusSquared));
    // with the buttons facing up, positive x points left and positive y points toward the player
    out.accel = {sample10(128 + 26*x + 65*(value("swing_left") - value("swing_right"))),
                 sample10(128 + 26*y + 65*(value("swing_back") - value("swing_forward"))),
                 sample10(128 + 26*z + 65*(value("swing_up") - value("swing_down")) + shake*value("shake"))};

    if (pointer) {
        out.pointer = down("point_center") ? IrPointer::FromScreen(0, 0)
            : IrPointer::FromScreen(value("point_right") - value("point_left"),
                                    value("point_down") - value("point_up"));
    }

    auto stick = [&](const char* positive, const char* negative) {
        return sample(128 + 100*(value(positive) - value(negative)));
    };
    auto& data = out.extension;
    if (extension == Extension::Nunchuk) {
        const float shakeG = shake * value("nunchuk_shake") / 26.f;
        const auto az = sample10(kNunchukOneG + (kNunchukOneG - 128) * shakeG);
        data = {stick("nunchuk_right", "nunchuk_left"), stick("nunchuk_up", "nunchuk_down"),
                128, 128, static_cast<uint8_t>(az >> 2),
                static_cast<uint8_t>(((az & 3) << 6) | (3 ^ bits({"nunchuk_z", "nunchuk_c"})))};
    } else if (extension == Extension::Classic) {
        auto& analog = out.classicAnalog;
        auto axis = [&](int index, const char* positive, const char* negative) {
            const float pos = 128 + 100*(value(positive) - value(negative));
            const auto raw = sample10(pos);
            analog[index] = static_cast<uint8_t>(raw >> 2);
            analog[4] |= (raw & 3) << (2*index);
            return sample(pos);
        };
        const auto lx = axis(0, "classic_lxright", "classic_lxleft") >> 2;
        const auto rx = axis(1, "classic_rxright", "classic_rxleft") >> 3;
        const auto ly = axis(2, "classic_lyup", "classic_lydown") >> 2;
        const auto ry = axis(3, "classic_ryup", "classic_rydown") >> 3;
        analog[5] = sample(255*value("classic_l"));
        analog[6] = sample(255*value("classic_r"));
        const auto lt = analog[5] >> 3;
        data[0] = lx | ((rx >> 3) << 6);
        data[1] = ly | (((rx >> 1) & 3) << 6);
        data[2] = ry | ((lt >> 3) << 5) | ((rx & 1) << 7);
        data[3] = ((lt & 7) << 5) | (analog[6] >> 3);
        data[4] = ~bits({nullptr, "classic_r", "classic_plus", "classic_home", "classic_minus",
                         "classic_l", "classic_down", "classic_right"});
        data[5] = ~bits({"classic_up", "classic_left", "classic_zr", "classic_x", "classic_a",
                         "classic_y", "classic_b", "classic_zl"});
    }
    return out;
}

} // namespace Wiimote
