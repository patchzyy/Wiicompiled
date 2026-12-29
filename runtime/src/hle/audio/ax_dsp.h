#pragma once

#include <atomic>
#include <cstdint>

namespace WiiDsp {

// the accelerator sees the configured mem2 size, even when the host reserves more.
inline std::atomic<uint32_t> g_aramMem2Mask{0x03ffffffu};

inline void ConfigureAram(bool extraMemory) {
    g_aramMem2Mask.store(extraMemory ? 0x07ffffffu : 0x03ffffffu, std::memory_order_relaxed);
}

inline uint32_t AramWriteAddress(uint32_t address) {
    return 0x10000000u | (address & g_aramMem2Mask.load(std::memory_order_relaxed));
}

inline uint32_t AramReadAddress(uint32_t address) {
    return (address & 0x10000000u) ? AramWriteAddress(address) : address & 0x01ffffffu;
}

}

namespace AxDspHle {

void Init();
void Stop();

uint32_t CheckInit();
void BootTask(uint32_t taskPtr);
void AddTask(uint32_t taskPtr);
void SendMailToDSP(uint32_t mail);
uint32_t CheckMailToDSP();
uint32_t CheckMailFromDSP();
uint32_t ReadMailFromDSP();
uint32_t AssertTask(uint32_t taskPtr);
bool HasDeferredCallbacks();
bool UsesDspProgram();
void ServiceDeferredCallbacks();

// INVARIANT: no guest code may observe mix output before this returns. Called from
// Audio_HLE_Tick before the AI DMA block reaches the backend and before the AI callback
// runs __AXOutNewFrame, the two places guest code reads the mix's PB/output/aux data.
// Cheap when the mix already finished (the normal case).
void JoinMixWorker();

// True while a deferred mix is queued or still running.
bool MixWorkerBusy();

// Joins and tears down the mix worker thread. Call before the guest memory map
// is destroyed or re-created.
void ShutdownMixWorker();

void SetMixWorkerEnabled(bool enabled);

void InitAram();

}
