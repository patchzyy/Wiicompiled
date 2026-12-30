#pragma once

// Runs one translated guest call on a host worker thread while the calling guest thread is
// parked (suspended), so every other guest thread keeps running on the guest host thread. Only
// for calls that touch nothing but memory their guest thread owns; see Run for the contract.

#include <cstdint>
#include <functional>

#include "guest_function_imports.h"

struct CpuContext;

namespace OsHostCall {

// Runs entry(cpu) on the worker and parks the current guest thread until it finishes, then
// hands the worker's register file back in *cpu exactly as an inline call would leave it.
// Returns false without side effects when the call cannot be moved; the caller then runs it
// inline. stackReserve must cover the deepest guest stack the call can use below r1: other
// guest code that runs while the thread is parked starts below it.
// on cancellation, release any unclaimed result after the worker finishes.
bool Run(CpuContext* cpu, uint32_t address, std::function<void(CpuContext*)> entry, uint32_t stackReserve,
         std::function<void()> onCancel = {});

// Scheduler pump: resumes the parked owner once its call has finished.
void ResumeCompleted(CpuContext* cpu);

// Once a call has overlapped a frame, prefer its completion event to
// sleeping until the next idle poll. The scheduler still services real VI.
void OnPresent();
bool WaitForPendingCompletion();

// OSCancelThread: waits out the thread's in-flight call so nothing writes its memory after it dies.
void RetireForCancel(uint32_t threadPtr);

// Process teardown: waits out any in-flight call and stops the worker.
void Shutdown();

// DMA-class guest RAM writes from HLE natives. The worker defers them to the guest thread,
// which owns the GX notification path.
void NotifyGuestRamDmaWrite(uint32_t addr, uint32_t size);
void NotifyGuestCacheOp(uint32_t addr, uint32_t size, bool invalidate);

} // namespace OsHostCall
