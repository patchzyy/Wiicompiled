#include "abi_bridge.h"
#include "guest_function_imports.h"
#include "recomp_mod_loader.h"

// StaticR.rel's _prolog runs its constructors and enters the game. a mod patches the module right
// before that and starts its own code right after, like Kamek does on a console.
extern "C" void RunStaticRProlog(CpuContext* ctx) {
    RecompMod::RunMemoryInitializers();
    GUEST_FUNC(RelProlog)(ctx);
    RecompMod::RunPostRelInitializers();
}

REGISTER_NATIVE_FUNCTION_AS(RelProlog, RunStaticRProlog);
