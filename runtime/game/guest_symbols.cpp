#include "guest_abi/guest_symbols.h"

#define GUEST_SYMBOL(name, value) template <> const uint32_t GuestSymbol<#name>::address = value;
#include "generated/guest_symbols.inc"
#undef GUEST_SYMBOL

namespace {

constexpr GuestSymbolCopy kSymbols[] = {
#define GUEST_SYMBOL(name, value) {#name, value},
#include "generated/guest_symbols.inc"
#undef GUEST_SYMBOL
};

constexpr GuestSymbolCopy kCopies[] = {
#define GUEST_SYMBOL(name, value)
#define GUEST_SYMBOL_COPY(name, value) {#name, value},
#include "generated/guest_symbols.inc"
#undef GUEST_SYMBOL_COPY
#undef GUEST_SYMBOL
    {"", kMissingGuestSymbols},
};

} // namespace

std::span<const GuestSymbolCopy> GuestSymbolCopies() {
    return std::span(kCopies).first(std::size(kCopies) - 1);
}

const char* MissingGuestSymbolName(uint32_t address) {
    if (IsGuestSymbolKnown(address)) {
        return nullptr;
    }
    // data symbols are read through offsets, so the nearest one below is the one meant
    const char* name = nullptr;
    for (const auto& symbol : kSymbols) {
        if (!IsGuestSymbolKnown(symbol.address) && symbol.address <= address) {
            name = symbol.name;
        }
    }
    return name;
}
