#pragma once

// Guest addresses are named by their symbol in the game's MAP.txt, never by number, so the same
// runtime source serves every game.
//
//   GUEST_ADDRESS(OS::sAlarmQueue)     the address of that symbol in the running game
//
// The translator writes generated/guest_symbols.inc from MAP.txt. Translated code sees the
// addresses as constants; the runtime library gets them at link time from runtime/game, so it can
// be compiled once for all games. A symbol the map does not have gets an address in an unmapped
// range: a native bound to it is not registered, and touching it as data names it in the crash log.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>

template <size_t N>
struct GuestSymbolName {
    char text[N];
    consteval GuestSymbolName(const char (&name)[N]) { std::copy_n(name, N, text); }
};

inline constexpr uint32_t kMissingGuestSymbols = 0xF0000000u;

constexpr bool IsGuestSymbolKnown(uint32_t address) { return address < kMissingGuestSymbols; }

// The symbol behind a missing address, or null when the address is an ordinary one.
const char* MissingGuestSymbolName(uint32_t address);

// Linkers can leave several copies of an inline function; these are the ones after the first.
struct GuestSymbolCopy {
    const char* name;
    uint32_t address;
};
std::span<const GuestSymbolCopy> GuestSymbolCopies();

#if defined(MKW_TRANSLATED_CODE)

template <GuestSymbolName Name>
inline constexpr uint32_t kGuestAddress = 0;

#define GUEST_SYMBOL(name, address) template <> inline constexpr uint32_t kGuestAddress<#name> = address;
#include "generated/guest_symbols.inc"
#undef GUEST_SYMBOL

#define GUEST_ADDRESS_OF(text) (::kGuestAddress<text>)

#else

template <GuestSymbolName Name>
struct GuestSymbol {
    static const uint32_t address;
};

#if defined(__clang__)
#pragma clang diagnostic ignored "-Wundefined-var-template"
#endif

#define GUEST_ADDRESS_OF(text) (::GuestSymbol<text>::address)

#endif

#define GUEST_ADDRESS(symbol) GUEST_ADDRESS_OF(#symbol)
