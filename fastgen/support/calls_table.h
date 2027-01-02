// what the runtime headers say about every sdk function translated code knows by name
#pragma once
#include <cstdint>
#include <span>

enum class NativeKind : uint8_t { None, Cpu, Typed };

struct NativeCallInfo {
    const char *symbol; // name in MAP.txt
    NativeKind kind = NativeKind::None;
    bool pure = false;       // touches no CpuContext, callable with plain values
    bool interrupts = false; // may leave interrupt work that needs a flushed context
    bool options = false;    // the user's settings change its arguments
    bool result = false;
    uint8_t arguments = 0;
};

std::span<const NativeCallInfo> native_call_table();
