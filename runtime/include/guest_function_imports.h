#pragma once

// base translations the runtime calls directly, named by MAP.txt symbol and resolved through the
// function registry on first use.
//   GUEST_FUNC(InsertAlarm)(ctx);
// A native registered with REGISTER_NATIVE_WRAPPER_AS calls through with GUEST_NEXT instead,
// so a mod overlay at the same address still runs.

#include "guest_abi/cpu_context.h"
#include "guest_abi/guest_symbols.h"

namespace GuestFunctions {
using Entry = void (*)(CpuContext*);

// The base translation at a guest address, also where a native or mod overrides it.
Entry BaseTranslation(uint32_t address);

// The translation a native wrapper sits on top of: the winning mod overlay, else the base
// translation.
Entry NextTranslation(uint32_t address);
} // namespace GuestFunctions

#define GUEST_FUNC(symbol)                                                                          \
    (*[] {                                                                                         \
        static const auto entry = ::GuestFunctions::BaseTranslation(GUEST_ADDRESS_OF(#symbol));   \
        return entry;                                                                              \
    }())

#define GUEST_NEXT(symbol)                                                                          \
    (*[] {                                                                                         \
        static const auto entry = ::GuestFunctions::NextTranslation(GUEST_ADDRESS_OF(#symbol));   \
        return entry;                                                                              \
    }())
