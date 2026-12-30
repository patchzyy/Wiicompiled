#pragma once

#include <cstdint>

// the memory mapped devices of the console, for guest code that has no native. they share their state
// with the natives, so a game can use both. only guest threads get here, on the one host thread they
// share, and no access runs guest code: interrupts wait for ServiceInterrupts.
namespace HardwareRegisters {

// one access of 1, 2 or 4 bytes anywhere in the register window, in guest byte order.
uint32_t Read(uint32_t address, uint32_t size);
void Write(uint32_t address, uint32_t size, uint32_t value);

// numbered the way the sdk's interrupt handler table is
enum Interrupt : uint32_t {
    kDspAiInterrupt = 5,
    kDspAramInterrupt = 6,
    kAiInterrupt = 8,
    kExiTransferInterrupt = 10, // plus 3 for each channel
    kSiInterrupt = 20,
    kViInterrupt = 24,
};

// sets the line of a device. it stays up until the guest acknowledges it in the device's register.
void Raise(uint32_t interrupt);
// runs the guest's own handler of every line that is up and not masked.
void ServiceInterrupts();
// one retrace for a game whose own video driver installed a handler.
void Retrace();

} // namespace HardwareRegisters
