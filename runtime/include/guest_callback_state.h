#pragma once

namespace GuestCallbacks {
// Saved and restored with the executing host fiber.
inline thread_local bool nandDraining = false;

// set while finished device work still owes the guest a callback. delivers what it can and returns whether it did.
inline bool (*completionPump)() = nullptr;
}
