#pragma once

#include <cstdint>

// The PowerPC small-data-area bases are game data: the translator writes them from the project
// manifest into generated/RuntimeConfig.h. Runtime code reads them through these link-time
// constants instead of including that header, so no runtime object depends on a particular game
// and the runtime can ship precompiled. runtime/cmake/runtime_config_binding.cpp defines them from
// the generated header inside each product's own generated-code target.
extern "C" {
extern const uint32_t kGuestSda1Base;  // _SDA_BASE_ (r13): .sdata/.sbss
extern const uint32_t kGuestSda2Base;  // _SDA2_BASE_ (r2): .sdata2/.sbss2
}
