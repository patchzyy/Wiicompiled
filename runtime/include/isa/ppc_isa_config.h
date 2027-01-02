#pragma once

#include <atomic>
#include <cstdint>

// helpers also access ctx through the current thread, so it can alias
#define MKW_RESTRICT
#if defined(__x86_64__)
#include <immintrin.h>
#elif defined(__aarch64__)
#include <arm_neon.h>
#else
#error "ppc_isa_config.h has no SIMD intrinsics header for this architecture"
#endif

inline constexpr bool MkwStateFreeAbiEnabled(uint32_t) noexcept
{
    return true;
}

#if defined(_WIN32)
#define MKW_PPC_FORCE_INLINE __forceinline
#define MKW_PPC_NO_INLINE __declspec(noinline)
#define MKW_PPC_INTERNAL_CALL __regcall
#else
// __forceinline/__declspec are MS-extension keywords Clang only recognizes when targeting
// Windows (MSVC or mingw); native Linux Clang needs the GNU-attribute spellings instead.
// __regcall has no portable non-Windows equivalent worth chasing here - the extra register
// args it saves matter for the hot PPC interpreter loop on Windows, but plain calls are fine
// elsewhere.
#define MKW_PPC_FORCE_INLINE __attribute__((always_inline)) inline
#define MKW_PPC_NO_INLINE __attribute__((noinline))
#define MKW_PPC_INTERNAL_CALL
#endif
#define MKW_PPC_ALWAYS_INLINE_BODY __attribute__((always_inline))
// Translated state-free bodies are only called directly from other translated code, never through
// the registry or a host caller, so on Windows x64 they use System V: six integer argument
// registers, a 16-byte register result, and no callee-saved XMM6-XMM15, RSI or RDI. A Win64 caller
// saves those once where it enters the region, and every frame still has unwind info.
#if defined(_WIN32) && defined(__x86_64__)
#define MKW_STATE_FREE_CALL __attribute__((sysv_abi))
#else
#define MKW_STATE_FREE_CALL
#endif
// Every translated function body is System V on Windows x64 as well, under its own symbol, so a
// direct call between two translated functions saves no XMM6-XMM15, RSI or RDI. The public symbol
// keeps the Win64 convention for the registry, host code and any other declaration of it, and
// enters the body through MkwEnterTranslatedBody. Elsewhere the body is the public symbol.
#if defined(_WIN32) && defined(__x86_64__)
#define MKW_TRANSLATED_BODY_CALL __attribute__((sysv_abi))
#define MKW_TRANSLATED_BODY(symbol) symbol##_sysv
#define MKW_TRANSLATED_BODY_IS_DISTINCT 1
#else
#define MKW_TRANSLATED_BODY_CALL
#define MKW_TRANSLATED_BODY(symbol) symbol
#define MKW_TRANSLATED_BODY_IS_DISTINCT 0
#endif
#define MKW_PPC_COLD __attribute__((cold))

// clang can emit vzeroupper even before a preserve_all leaf returns.
#if defined(__x86_64__) && defined(__clang__)
#define MKW_PPC_COLD_PRESERVE MKW_PPC_NO_INLINE MKW_PPC_COLD __attribute__((preserve_most))
#if defined(__AVX__)
#define MKW_PPC_COLD_LEAF MKW_PPC_COLD_PRESERVE
#else
#define MKW_PPC_COLD_LEAF MKW_PPC_NO_INLINE MKW_PPC_COLD __attribute__((preserve_all))
#endif
#else
#define MKW_PPC_COLD_PRESERVE MKW_PPC_NO_INLINE MKW_PPC_COLD
#define MKW_PPC_COLD_LEAF MKW_PPC_NO_INLINE MKW_PPC_COLD
#endif


using MkwStateFreeResult2 = uint64_t __attribute__((ext_vector_type(2)));
