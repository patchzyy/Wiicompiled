#pragma once

// guest addresses are named by their symbol in the game's MAP.txt, never by number, so the same
// runtime source serves every game.
//
//   GUEST_ADDRESS(OS::sAlarmQueue)     the address of that symbol in the running game
//
// the translator writes two files from MAP.txt. the runtime library gets its addresses at link time
// from generated/guest_symbols.inc, through runtime/game, so it can be compiled once for all games.
// translated code sees them as constants from generated/guest_symbols_translated.inc. that one only
// has the names the guest abi headers use, so a new name in the runtime does not recompile the game.
// a symbol the map does not have gets an address in an unmapped range: a native bound to it is not
// registered, and touching it as data names it in the crash log.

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

// the symbol behind a missing address, or null when the address is an ordinary one.
const char* MissingGuestSymbolName(uint32_t address);

// linkers can leave several copies of an inline function; these are the ones after the first.
struct GuestSymbolCopy {
    const char* name;
    uint32_t address;
};
std::span<const GuestSymbolCopy> GuestSymbolCopies();

// a pack changed the function at this address, so the translated one has to run instead of ours.
bool IsNativeDisabled(uint32_t address);

#if defined(MKW_TRANSLATED_CODE)

// left undefined, so a name the generated file does not have is a compile error
template <GuestSymbolName Name>
struct TranslatedGuestSymbol;

#define GUEST_SYMBOL(name, value) \
    template <> struct TranslatedGuestSymbol<#name> { static constexpr uint32_t kAddress = value; };
#include "generated/guest_symbols_translated.inc"
#undef GUEST_SYMBOL

#define GUEST_ADDRESS_OF(text) (::TranslatedGuestSymbol<text>::kAddress)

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
