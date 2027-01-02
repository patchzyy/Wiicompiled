#pragma once

#include "hle/network_deferred_contract.h"
#include "network_internal.h"

#include <cstdint>
#include <optional>
#include <span>

namespace NetworkReplay {

struct Request {
    NetworkHle::DeviceKind device;
    uint32_t command;
    std::span<const NetworkHle::IoVector> inputs;
    std::span<const NetworkHle::IoVector> outputs;
};

// sits between the game's socket calls and the network. guest thread only.
class Tap {
public:
    virtual ~Tap() = default;
    virtual bool Playing() const = 0;
    // once per completion pump.
    virtual void Pump() = 0;
    // identifies the call that is being started, for its completion.
    virtual uint32_t Call() const = 0;

    // recording, after the real thing.
    virtual void Answered(const Request& request, int32_t result) = 0;
    virtual void Started(const Request& request, const NetworkDeferredContract::StartOutcome& outcome) = 0;
    virtual void Completed(uint32_t call, int32_t result) = 0;

    // playing, instead of it. a wait that is over stays current until its answer is written.
    virtual int32_t Answer(const Request& request) = 0;
    virtual NetworkDeferredContract::StartOutcome Start(const Request& request) = 0;
    virtual std::optional<uint32_t> NextReady() = 0;
    virtual int32_t WriteAnswer() = 0;
};

inline Tap* tap = nullptr;

template <typename Run>
int32_t Direct(NetworkHle::DeviceKind device, uint32_t command, std::span<const NetworkHle::IoVector> inputs,
               std::span<const NetworkHle::IoVector> outputs, Run&& run) {
    if (!tap) return run();
    const Request request{device, command, inputs, outputs};
    if (tap->Playing()) return tap->Answer(request);
    const int32_t result = run();
    tap->Answered(request, result);
    return result;
}

} // namespace NetworkReplay
