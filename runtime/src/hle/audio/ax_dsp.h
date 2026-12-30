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
// false when the guest's own sdk code has to manage the task.
bool AddTask(uint32_t taskPtr);
void SendMailToDSP(uint32_t mail);
void AssertInterrupt();
uint32_t CheckMailToDSP();
uint32_t CheckMailFromDSP();
// the top bit says whether the mail is new.
uint32_t PeekMailFromDSP();
uint32_t ReadMailFromDSP();
uint32_t AssertTask(uint32_t taskPtr);
// the mailbox and control registers, by their offset from 0xcc005000.
uint16_t ReadRegister(uint32_t offset);
void WriteRegister(uint32_t offset, uint16_t value);
// also gives a real program the time that went by since the last call.
bool HasDeferredCallbacks(uint32_t elapsedMicros = 0);
// true while a program other than AX runs on the dsp core.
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
