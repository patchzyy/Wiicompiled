// Binds the game's generated/RuntimeConfig.h to the link-time SDA constants the runtime reads
// (runtime/include/guest_sda_bases.h). Compiled into each product's generated-code target, never
// into the game-independent runtime, and kept outside the globbed src/ tree so it cannot be picked
// up there. There is deliberately no stub: a missing RuntimeConfig.h fails this compile, as it
// always has, instead of linking a runtime that seeds r2/r13 with made-up bases.
#include "guest_sda_bases.h"

#include "generated/RuntimeConfig.h"

extern "C" {

// The extern declarations in guest_sda_bases.h give these external linkage; namespace-scope
// const objects would otherwise be internal. Both are constant-initialized, so no static
// initialization order applies.
const uint32_t kGuestSda1Base = RuntimeConfig::SDA1_BASE;
const uint32_t kGuestSda2Base = RuntimeConfig::SDA2_BASE;

} // extern "C"
