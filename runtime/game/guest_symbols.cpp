// for builds that clang links. GuestSymbols.cs writes the same symbols for everyone else.
#include "guest_abi/guest_symbols.h"

#define GUEST_SYMBOL(name, value) template <> const uint32_t GuestSymbol<#name>::address = value;
#include "generated/guest_symbols.inc"
#undef GUEST_SYMBOL
