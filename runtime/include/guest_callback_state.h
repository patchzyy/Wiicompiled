#pragma once
#include "platform/thread_local.h"

namespace GuestCallbacks {
// Saved and restored with the executing host fiber.
#if MKW_EMULATED_TLS
MKW_TLS_GLOBAL(bool, nandDraining, false)
#define nandDraining MKW_TLS_REF(nandDraining)
#else
inline thread_local bool nandDraining = false;
#endif
}
