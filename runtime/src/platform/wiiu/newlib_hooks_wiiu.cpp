// newlib hooks the Wii U build must define.
//
// newlib's pthread_key_* (libsysbase) and libstdc++'s virtual-call guard look these up as weak
// symbols and only call them when they are linked in. wut leaves them undefined, and a weak
// undefined symbol does not survive the .rpx conversion: its address stops reading as zero
// after relocation, so `if (hook) hook()` jumps into unrelated code. libstdc++ creates thread
// keys during static initialisation, which with no definition here sent the process back to
// its entry point over and over. Defining them makes the checks true and the calls real.
#include "platform/thread_local.h"

#include <coreinit/debug.h>

#include <cerrno>
#include <cstdint>

extern "C" {

// Thread-specific keys over the same per-thread blocks MKW_EMULATED_TLS uses. Destructors are
// not run when a thread exits; the runtime's threads live as long as the process.
int __syscall_tls_create(uint32_t* key, void (*)(void*)) {
    if (key == nullptr) {
        return EINVAL;
    }
    *key = MkwTls::AllocateIndex();
    return 0;
}

int __syscall_tls_set(uint32_t key, const void* value) {
    if (key == 0 || key >= MkwTls::kMaxSlots) {
        return EINVAL;
    }
    MkwTls::CurrentBlock()[key] = const_cast<void*>(value);
    return 0;
}

void* __syscall_tls_get(uint32_t key) {
    if (key == 0 || key >= MkwTls::kMaxSlots) {
        return nullptr;
    }
    return MkwTls::CurrentBlock()[key];
}

int __syscall_tls_delete(uint32_t) { return 0; }

void __cxa_pure_virtual() { OSFatal("Wiicompiled: pure virtual function called"); }

} // extern "C"
