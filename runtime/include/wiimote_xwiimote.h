// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "wiimote_native_protocol.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

struct xwii_iface;

namespace Wiimote::Native {

struct DeviceStats {
    uint64_t keyPresses = 0;
    uint64_t keyReleases = 0;
    uint64_t accelEvents = 0;
    uint64_t rumbleChanges = 0;
    uint64_t ledWrites = 0;
    uint64_t outputErrors = 0;
};

// Enumerates kernel-owned remotes, without pairing or changing Bluetooth state.
std::vector<std::string> Enumerate(std::string& error);

class Device {
public:
    static std::unique_ptr<Device> Open(const std::string& syspath, std::string& error);
    ~Device();
    Device(const Device&) = delete;
    Device& operator=(const Device&) = delete;
    // Same framing as SDL HIDAPI: id first, no HID transaction prefix.
    int Read(Report& report, int timeoutMs, unsigned* generation = nullptr);
    int Write(const uint8_t* data, size_t size);
    unsigned AdvanceGeneration();
    void ResetProtocol(uint8_t playerLed = 0, unsigned generation = 0); // guest link boundary; keeps current physical input
    void DiscardPastPresses();
    bool ConsumePress() { return m_lastPressUs.exchange(-1) > m_disconnectedUs.load(); }
    bool Writable() const { return m_writable; }
    const std::string& Address() const { return m_address; }
    DeviceStats Stats();

private:
    Device() = default;
    void SetLeds(uint8_t leds);
    unsigned m_requestedGeneration = 0;
    unsigned m_generation = 0;
    uint8_t m_playerLed = 0;
    xwii_iface* m_iface = nullptr;
    bool m_writable = false;
    bool m_rumbleTouched = false;
    uint8_t m_ledsTouched = 0;
    uint8_t m_originalLeds = 0;
    bool m_appliedRumble = false;
    bool m_trace = false;
    std::atomic<int64_t> m_lastPressUs{-1};
    std::atomic<int64_t> m_disconnectedUs{-1};
    uint16_t m_buttons = 0;
    std::string m_address;
    DeviceStats m_stats;
    std::array<int32_t, 3> m_accel{};
    std::mutex m_mutex;
    Protocol m_protocol;
    std::chrono::steady_clock::time_point m_nextSample{};
    std::set<uint32_t> m_logged;
};
} // namespace Wiimote::Native
