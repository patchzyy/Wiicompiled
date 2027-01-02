#include "guest_abi/guest_symbols.h"

std::span<const GuestSymbolCopy> GuestSymbolCopies() { return {}; }

bool IsNativeDisabled(uint32_t) { return false; }

const char* MissingGuestSymbolName(uint32_t address) {
    return IsGuestSymbolKnown(address) ? nullptr : "Test::Missing";
}
