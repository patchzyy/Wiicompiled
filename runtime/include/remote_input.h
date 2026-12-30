#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <initializer_list>
#include <cstdint>
#include <numbers>

namespace Wiimote {

enum class Extension { None, Nunchuk, Classic };

// the nunchuk measures 51 counts per g, the remote measures 26
inline constexpr uint8_t kNunchukOneG = 0xB3;
inline constexpr uint8_t kNunchukStickRadius = 0x60;
inline constexpr uint8_t kClassicStickRadius = 0x61;
inline constexpr float kGravity = 9.80665f;

// a ten-bit accelerometer sample
inline uint16_t AccelSample(float acceleration, float countsPerG = 26.f) {
    return static_cast<uint16_t>(std::clamp(std::lround(4*(128.f + acceleration * countsPerG / kGravity)), 0L, 1023L));
}

struct IrPointer {
    int16_t x = -1, y = -1;

    // screen edges are -1 and 1, only x is mirrored by the ir camera
    static IrPointer FromScreen(float x, float y) {
        if (!(x >= -1 && x <= 1 && y >= -1 && y <= 1)) return {};
        // truncate in camera space, keeping both lights inside kpad's 0.05 tracking margin
        return {static_cast<int16_t>(512 - 400 * x), static_cast<int16_t>(384 + 350 * y)};
    }

    static IrPointer FromSurface(float x, float y, uint32_t width, uint32_t height, float aspect);
};

// the movement behind the accelerometer samples, for the gyroscope
struct RemoteMotion {
    float roll{}, pitch{}; // radians. positive leans right and nose down
    float swingLeft{}, swingUp{};
    std::array<float, 3> force{}; // on top of gravity, along the remote's axes
};

struct RemoteInput {
    uint16_t buttons{};
    std::array<uint16_t, 3> accel{512, 512, 616}; // ten-bit samples
    std::array<uint8_t, 6> extension{};
    IrPointer pointer;
    RemoteMotion motion;
    // format 2 uses ten-bit axes, format 3 rounds each axis to eight bits
    std::array<uint8_t, 7> classicAnalog{};
    std::array<uint8_t, 4> classicSticks8{};
};

// values are unsigned magnitudes, including each half of a stick
template<class Read>
RemoteInput MapRemoteInput(Extension extension, Read value, bool pointer, uint64_t nowUs) {
    RemoteInput out;
    auto down = [&](const char* key) { return value(key) >= 0.5f; };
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

    const float shake = (nowUs / 50000) % 2 ? 80.f : -80.f;
    constexpr float kSwing = 2.5f * kGravity;
    constexpr double kMaxTilt = 85.0 * std::numbers::pi / 180.0;
    auto tilt = [&](const char* positive, const char* negative) {
        const double axis = static_cast<double>(value(positive)) - value(negative);
        return static_cast<float>(kMaxTilt * axis);
    };
    const float roll = tilt("tilt_right", "tilt_left");
    const float pitch = tilt("tilt_up", "tilt_down");
    const float sinRoll = std::sin(roll), cosRoll = std::cos(roll);
    const float sinPitch = std::sin(pitch), cosPitch = std::cos(pitch);

    // with the buttons facing up, positive x points left and positive y points toward the player
    const float swingLeft = value("swing_left") - value("swing_right");
    const float swingUp = value("swing_up") - value("swing_down");
    const float x = kSwing * swingLeft;
    const float y = kSwing * (value("swing_back") - value("swing_forward"));
    const float lift = kSwing * swingUp;
    // apply pitch then roll to gravity and swing. shake stays on the remote's axis, opposite the nunchuk.
    const float shakeZ = -shake * value("shake") / 26.f * kGravity;
    auto tilted = [&](float z) {
        return std::array{cosRoll*x - sinRoll*sinPitch*y + sinRoll*cosPitch*z,
                          cosPitch*y + sinPitch*z,
                          -sinRoll*x - cosRoll*sinPitch*y + cosRoll*cosPitch*z + shakeZ};
    };
    const auto accel = tilted(kGravity + lift);
    out.accel = {AccelSample(accel[0]), AccelSample(accel[1]), AccelSample(accel[2])};
    // a shake also rocks the remote by about eight degrees
    out.motion = {roll, pitch + 0.045f * shakeZ / kGravity, swingLeft, swingUp, tilted(lift)};

    if (pointer) {
        out.pointer = down("point_center") ? IrPointer::FromScreen(0, 0)
            : IrPointer::FromScreen(value("point_right") - value("point_left"),
                                    value("point_down") - value("point_up"));
    }

    // a full binding represents the calibrated travel along its axis
    auto stick = [&](const char* positive, const char* negative, int radius) {
        const double axis = static_cast<double>(value(positive)) - value(negative);
        return std::clamp(axis, -1.0, 1.0) * (radius / 127.0);
    };
    // round at the report's precision. the positive half has one fewer step.
    auto sampleAxis = [](double axis, int center) {
        return std::lround(center + axis * (axis > 0 ? center - 1 : center));
    };
    auto& data = out.extension;
    if (extension == Extension::Nunchuk) {
        const auto sx = stick("nunchuk_right", "nunchuk_left", kNunchukStickRadius);
        const auto sy = stick("nunchuk_up", "nunchuk_down", kNunchukStickRadius);
        const float nunchukShake = shake * value("nunchuk_shake") / 26.f * kGravity;
        const auto az = AccelSample(kGravity + nunchukShake, kNunchukOneG - 128);
        data = {static_cast<uint8_t>(sampleAxis(sx, 128)), static_cast<uint8_t>(sampleAxis(sy, 128)),
                128, 128, static_cast<uint8_t>(az >> 2),
                static_cast<uint8_t>(((az & 3) << 6) | (3 ^ bits({"nunchuk_z", "nunchuk_c"})))};
    } else if (extension == Extension::Classic) {
        auto& analog = out.classicAnalog;
        auto axis = [&](int index, int center, const char* positive, const char* negative) {
            const auto pos = stick(positive, negative, kClassicStickRadius);
            const auto raw = sampleAxis(pos, 512);
            out.classicSticks8[index] = static_cast<uint8_t>(sampleAxis(pos, 128));
            analog[index] = static_cast<uint8_t>(raw >> 2);
            analog[4] |= (raw & 3) << (2*index);
            return sampleAxis(pos, center);
        };
        const auto lx = axis(0, 32, "classic_lxright", "classic_lxleft");
        const auto rx = axis(1, 16, "classic_rxright", "classic_rxleft");
        const auto ly = axis(2, 32, "classic_lyup", "classic_lydown");
        const auto ry = axis(3, 16, "classic_ryup", "classic_rydown");
        // each binding supplies both analog pressure and the full-pull click
        uint8_t clicks = 0;
        auto trigger = [&](int index, const char* key, uint8_t mask) {
            double pressure = std::max<double>(0, value(key));
            if (pressure >= 0.9) {
                clicks |= mask;
                pressure = 1;
            }
            analog[index] = static_cast<uint8_t>(std::lround(255 * pressure));
            return std::lround(31 * pressure);
        };
        const auto lt = trigger(5, "classic_l", 0x20);
        const auto rt = trigger(6, "classic_r", 0x02);
        data[0] = lx | ((rx >> 3) << 6);
        data[1] = ly | (((rx >> 1) & 3) << 6);
        data[2] = ry | ((lt >> 3) << 5) | ((rx & 1) << 7);
        data[3] = ((lt & 7) << 5) | rt;
        data[4] = ~(clicks | bits({nullptr, nullptr, "classic_plus", "classic_home", "classic_minus",
                                   nullptr, "classic_down", "classic_right"}));
        data[5] = ~bits({"classic_up", "classic_left", "classic_zr", "classic_x", "classic_a",
                         "classic_y", "classic_b", "classic_zl"});
    }
    return out;
}

// extension buttons are active low. sticks and motion don't count.
inline bool AnyButtonDown(const RemoteInput& input, Extension extension) {
    const auto& data = input.extension;
    if (input.buttons) return true;
    if (extension == Extension::Nunchuk) return (data[5] & 3) != 3;
    return extension == Extension::Classic && (data[4] & data[5]) != 0xFF;
}

} // namespace Wiimote
