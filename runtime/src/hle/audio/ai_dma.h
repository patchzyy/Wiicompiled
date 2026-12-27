#pragma once

#include "audio_dma_clock.h"
#include "hle/os/os_interrupt.h"

#include <cstdint>
#include <optional>
#include <utility>

struct AIDmaCallback {
    bool initialized = false;
    uint32_t address = 0;
    uint32_t stack = 0;

    uint32_t Initialize(uint32_t callbackStack) {
        if (initialized) return 0;
        initialized = true;
        address = 0;
        stack = callbackStack;
        return kInterruptMaskDspAi;
    }
};

struct AIDma {
    static constexpr uint32_t DefaultRate = 32000;
    static constexpr uint32_t RateBit = 0x40;
    static constexpr uint32_t Channels = 2;
    static constexpr uint32_t BytesPerFrame = Channels * sizeof(int16_t);

    struct Buffer {
        uint32_t startAddr = 0;
        uint32_t length = 0;
    };

    struct Transfer : Buffer {
        uint32_t sampleRate;
    };

    Buffer programmed;
    Buffer active;
    std::optional<Transfer> completed;
    uint32_t sampleRate = DefaultRate;
    uint32_t stoppedBytesLeft = 0;
    bool enabled = false;
    bool startPending = false;
    bool interruptPending = false;
    AudioDmaClock clock;

    static uint32_t InitialControl(uint32_t control) {
        constexpr uint32_t streamPlayback = 1u;
        constexpr uint32_t streamInterrupts = 0x14u;
        constexpr uint32_t resetCounter = 0x20u;
        return (control & ~(streamPlayback | streamInterrupts)) | resetCounter | RateBit;
    }

    void SetControl(uint32_t control) {
        const uint32_t rate = (control & RateBit) ? DefaultRate : 48000u;
        if (sampleRate != rate) {
            clock.ChangeSampleRate(sampleRate, rate);
            sampleRate = rate;
        }
    }

    void Configure(uint32_t address, uint32_t bytes) {
        programmed = {address & 0x1fffffe0u, bytes & 0x000fffe0u};
        if (enabled && !active.length) {
            // time spent with no transfer cannot advance a newly supplied buffer.
            clock = {};
            active = programmed;
        }
    }

    void Start() {
        if (enabled) return;
        enabled = true;
        active = programmed;
        startPending = true;
    }

    void Stop() {
        stoppedBytesLeft = BytesLeft();
        enabled = false;
        startPending = false;
        interruptPending = false;
        completed.reset();
        clock = {};
    }

    void Advance(uint32_t micros, bool mixing, bool tickActive) {
        if (!enabled || !active.length) return;
        const double duration = static_cast<double>(active.length) / (sampleRate * BytesPerFrame);
        // let the current callback program the next transfer before draining a backlog.
        if (clock.Poll(micros, duration, mixing, tickActive || startPending || completed.has_value())) {
            completed = Transfer{active, sampleRate};
            active = programmed;
        }
    }

    std::optional<Transfer> Poll(uint32_t micros, bool mixing, bool tickActive) {
        Advance(micros, mixing, tickActive);
        if (!enabled || tickActive) return std::nullopt;
        if (startPending && (micros || clock.Pending() > 0)) {
            // the first interrupt signals the initial load, before any buffer completes.
            startPending = false;
            interruptPending = true;
            return Transfer{{}, sampleRate};
        }
        if (completed) interruptPending = true;
        return std::exchange(completed, std::nullopt);
    }

    bool TakeInterrupt(bool masked) {
        // the device latches one interrupt while dma keeps running.
        return !masked && std::exchange(interruptPending, false);
    }

    uint32_t BytesLeft() const {
        if (!enabled) return stoppedBytesLeft;
        // the hardware counter is zero-based, so the last 32-byte burst reads as zero.
        uint32_t length = active.length;
        if (!length) return 0;
        const double elapsed = clock.Pending() + AudioDmaClock::RoundingTolerance;
        auto transferred = static_cast<uint32_t>(elapsed * sampleRate * BytesPerFrame);
        if (transferred >= length) {
            if (!programmed.length) return 0;
            transferred = (transferred - length) % programmed.length;
            length = programmed.length;
        }
        return (length - transferred - 1u) & ~31u;
    }
};
