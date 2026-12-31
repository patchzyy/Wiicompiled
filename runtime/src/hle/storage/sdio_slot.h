#pragma once

#include "hle/runtime_parse_helpers.h"

// /dev/sdio with no card in the slot.
namespace EmptySdSlot {

constexpr uint32_t kResetCard = 0x04;
constexpr uint32_t kSendCommand = 0x07;
constexpr uint32_t kGetStatus = 0x0B;
constexpr uint32_t kRegisterEvent = 0x40;
constexpr uint32_t kUnregisterEvent = 0x41;

constexpr int32_t kNoCard = -4;
// what a waiting insert or remove event ends with when it is unregistered
constexpr int32_t kEventReleased = static_cast<int32_t>(0xC2100000u);

inline int32_t Request(uint32_t ioctl, uint32_t in, uint32_t inLen) {
    if (ioctl == kResetCard) return kNoCard;
    // the host controller answers without a card
    if (ioctl != kSendCommand) return 0;
    uint32_t command = 0;
    if (inLen >= 4) Memory::TryRead32(in, command);
    // a card never comes or goes, so the event must not fire
    if (command == kRegisterEvent) return kEventReleased;
    return command == kUnregisterEvent ? 0 : kNoCard;
}

inline void ClearOutput(uint32_t address, uint32_t size) {
    if (!address || !Memory::Contains(address, size)) return;
    for (uint32_t i = 0; i < size; ++i) Memory::Write8(address + i, 0);
}

inline int32_t Ioctl(uint32_t ioctl, uint32_t in, uint32_t inLen, uint32_t out, uint32_t outLen) {
    const int32_t result = Request(ioctl, in, inLen);
    // a zero status word has no card in it
    ClearOutput(out, outLen);
    return result;
}

inline int32_t Ioctlv(uint32_t ioctl, uint32_t numIn, uint32_t numOut, uint32_t vectors) {
    const uint64_t count = uint64_t{numIn} + numOut;
    if (!vectors || count > UINT32_MAX / 8u || !Memory::Contains(vectors, count * 8u)) return kNoCard;
    const RuntimeHle::IoVector in = numIn ? RuntimeHle::ReadIoVector(vectors, 0) : RuntimeHle::IoVector{};
    const int32_t result = Request(ioctl, in.address, in.size);
    for (uint32_t i = 0; i < numOut; ++i) {
        const auto out = RuntimeHle::ReadIoVector(vectors, numIn + i);
        ClearOutput(out.address, out.size);
    }
    return result;
}

} // namespace EmptySdSlot
