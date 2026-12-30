#include "memory.h"
#include "guest_function_imports.h"
#include "guest_interrupt_context.h"
#include "hle/hardware_registers.h"
#include "hle/os/guest_interrupt_scope.h"
#include "hle_stubs.h"
#include "ppc_runtime.h"
#include "audio_backend.h"
#include "ai_dma.h"
#include "ax_dsp.h"
#include "ax_internal.h"
#include "game_hooks.h"
#include "runtime_log.h"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

extern "C" uint32_t __OSSetInterruptHandler_hle(uint32_t interrupt, uint32_t handler);

namespace {
constexpr uint32_t kAIControl = 0xcd006c00u;
constexpr uint32_t kAIVolume = 0xcd006c04u;
constexpr uint32_t kBytesPerSample = sizeof(int16_t);

constexpr std::chrono::microseconds kMaxCatchUp{AudioDmaClock::MaxCatchUpUs};

struct AIDmaState {
    std::mutex mutex;
    AIDma dma;
    AIDmaCallback callback;
    bool tickActive = false;
    bool loggedBackendFailure = false;
    bool loggedMissingCallback = false;
    bool loggedAccessFailure = false;
};

AIDmaState g_ai{};

void InstallAudioHandler(uint32_t mask, uint32_t handler) {
    if (IsGuestSymbolKnown(handler)) __OSSetInterruptHandler_hle(std::countl_zero(mask), handler);
    __OSUnmaskInterrupts_hle(mask);
}

void RefreshDmaCallbackLocked() {
    // a translated registration can change these between native calls.
    const uint32_t address = GUEST_ADDRESS(AI::sDmaCallback);
    const uint32_t stack = GUEST_ADDRESS(AI::sCallbackStack);
    if (IsGuestSymbolKnown(address)) Memory::TryRead32(address, g_ai.callback.address);
    if (IsGuestSymbolKnown(stack)) Memory::TryRead32(stack, g_ai.callback.stack);
}

void InvokeAudioInterrupt(uint32_t callback, uint32_t stack, uint32_t task) {
    GuestInterruptScope scope;
    GuestInterruptCallbackContext interrupt;
    GuestOSInterruptContext context(interrupt.get());
    if (stack) interrupt.get()->gpr[1] = stack - 8;
    if (task) interrupt.get()->gpr[3] = task;
    InvokeIndirectCpu(callback, interrupt.get());
}

uint32_t ConsumeAudioPollDeltaMicros();

uint32_t RefreshDmaRateLocked() {
    // translated sdk code may change aidfr directly between polls.
    if (g_ai.callback.initialized || !IsGuestSymbolKnown(GUEST_ADDRESS(AIInit))) g_ai.dma.SetControl(Memory::Read32(kAIControl));
    return g_ai.dma.sampleRate;
}

void AdvanceDmaLocked() {
    if (!g_ai.dma.enabled) return;
    RefreshDmaRateLocked();
    g_ai.dma.Advance(ConsumeAudioPollDeltaMicros(), false, g_ai.tickActive);
}

void WriteAIControlLocked(uint32_t control) {
    AdvanceDmaLocked();
    Memory::Write32(kAIControl, control);
    g_ai.dma.SetControl(control);
}

// Audio degradation is invisible to the player except as silence, so every
// notice below reaches stderr unconditionally. The ones that sit on the
// per-DMA-frame path keep their one-shot latch in g_ai.
void ReportAudioProblem(const char* who, const char* what) {
    RT_LOGF(RT_TAG_AUDIO, "%s: %s\n", who, what);
    std::fflush(stderr);
}

bool EnsureAudioBackend(uint32_t sampleRate) {
    return AudioBackend::Instance().Init(sampleRate, AIDma::Channels);
}

bool PushAudioBlock(uint32_t startAddr, uint32_t bytes) {
    if (Memory::Contains(startAddr, bytes)) {
        return AudioBackend::Instance().PushWiiAiSamplesBE16(Memory::GetPointer(startAddr, bytes), bytes);
    }

    const uint32_t sampleCount = bytes / kBytesPerSample;
    if (sampleCount == 0) {
        return false;
    }
    std::vector<int16_t> samples(sampleCount);
    try {
        for (uint32_t i = 0; i < sampleCount; ++i) {
            const uint32_t addr = startAddr + i * kBytesPerSample;
            if (!Memory::Contains(addr, kBytesPerSample)) return false;
            samples[i] = static_cast<int16_t>(Memory::Read16(addr));
        }
    } catch (const Memory::AccessViolation&) {
        return false;
    }
    // Memory::Read16 has converted endianness, but the Wii AI frame order is
    // still right, left. Convert it to the host's left, right convention.
    for (uint32_t i = 0; i + 1 < sampleCount; i += 2) {
        std::swap(samples[i], samples[i + 1]);
    }
    return AudioBackend::Instance().PushSamplesLE16(samples.data(), samples.size());
}

} // namespace

void AxDspHle::InvokeAxTaskCallback(uint32_t task, DspCallback which) {
    const uint32_t callback = Memory::Read32(task + static_cast<uint32_t>(which));
    if (callback) InvokeAudioInterrupt(callback, 0, task);
}

extern "C" void AIClockInit_HLE(uint32_t clock_mode)
{
    // clock_mode is unused: AID/DSP rate is controlled separately by AI state, and
    // treating it as a sample-rate switch would break Wii AX's normal 32 kHz cadence.
    (void)clock_mode;
    uint32_t rate;
    {
        std::lock_guard<std::mutex> lock(g_ai.mutex);
        rate = RefreshDmaRateLocked();
    }
    if (!EnsureAudioBackend(rate)) {
        ReportAudioProblem("__AIClockInit", "audio backend init failed");
    }
}

PPC_NATIVE_OVERRIDE_VOID(__AIClockInit, AIClockInit_HLE, (uint32_t clock_mode), (clock_mode));

extern "C" void OSInitAudioSystem_HLE()
{
    AIClockInit_HLE(1);
    AxDspHle::InitAram();
}

PPC_NATIVE_OVERRIDE_VOID(__OSInitAudioSystem, OSInitAudioSystem_HLE, (), ());

extern "C" void OSStopAudioSystem_HLE()
{
    {
        std::lock_guard<std::mutex> lock(g_ai.mutex);
        g_ai.dma = {};
    }
    AxDspHle::Stop();
    Memory::TryWrite32(GUEST_ADDRESS(DSP::sInitialized), 0);
}

PPC_NATIVE_OVERRIDE_VOID(__OSStopAudioSystem, OSStopAudioSystem_HLE, (), ());



// do NOT stub Audio__Manager__Init / Audio__Manager__InitSelf: they must
// run translated to init AudioHandleHolder::sInstance, or createSceneSoundManager NULL-vtable crashes.


extern "C" void AIInit_HLE(uint32_t callback_stack_switch)
{
    uint32_t rate;
    uint32_t unmask;
    {
        std::lock_guard<std::mutex> lock(g_ai.mutex);
        unmask = g_ai.callback.Initialize(callback_stack_switch);
        if (unmask) {
            WriteAIControlLocked(AIDma::InitialControl(Memory::Read32(kAIControl)));
            Memory::Write32(kAIVolume, 0);
            Memory::TryWrite32(GUEST_ADDRESS(AI::sDmaCallback), 0);
            Memory::TryWrite32(GUEST_ADDRESS(AI::sCallbackStack), callback_stack_switch);
            Memory::TryWrite32(GUEST_ADDRESS(AI::sInitialized), 1);
            g_ai.loggedMissingCallback = false;
            g_ai.loggedAccessFailure = false;
        }
        rate = RefreshDmaRateLocked();
    }
    if (unmask) InstallAudioHandler(unmask, GUEST_ADDRESS(__AIDHandler));
    if (!EnsureAudioBackend(rate)) {
        ReportAudioProblem("AIInit", "audio backend init failed");
    } else {
        RT_LOG(RT_TAG_AUDIO) << "AIInit_HLE called: Audio subsystem initialized (HLE)" << std::endl;
    }
}

PPC_NATIVE_OVERRIDE_VOID(AIInit, AIInit_HLE, (uint32_t callback_stack_switch), (callback_stack_switch));

// times the sample counter of the audio hardware, which does not exist here.
extern "C" void AI_SRC_INIT_HLE() {}
PPC_NATIVE_OVERRIDE_VOID(__AI_SRC_INIT, AI_SRC_INIT_HLE, (), ());

extern "C" uint32_t AICheckInit_HLE()
{
    std::lock_guard<std::mutex> lock(g_ai.mutex);
    return g_ai.callback.initialized ? 1u : 0u;
}
REGISTER_NATIVE_FUNCTION(AICheckInit, AICheckInit_HLE);



extern "C" void DSPInit_HLE()
{
    if (AxDspHle::CheckInit()) return;
    AxDspHle::Init();
    Memory::TryWrite32(GUEST_ADDRESS(DSP::sInitialized), 1);
    InstallAudioHandler(kInterruptMaskDspDsp, GUEST_ADDRESS(__DSPHandler));
    RT_LOG(RT_TAG_AUDIO) << "DSPInit_HLE called: DSP hardware boundary initialized (HLE)" << std::endl;
}

PPC_NATIVE_OVERRIDE_VOID(DSPInit, DSPInit_HLE, (), ());

extern "C" uint32_t DSPCheckInit_HLE()
{
    return AxDspHle::CheckInit();
}
REGISTER_NATIVE_FUNCTION(DSPCheckInit, DSPCheckInit_HLE);

extern "C" void DSPAddTask_HLE(CpuContext* ctx)
{
    if (!AxDspHle::AddTask(ctx->gpr[3])) GUEST_NEXT(DSPAddTask)(ctx);
}
REGISTER_NATIVE_WRAPPER_AS(DSPAddTask, DSPAddTask_HLE);

extern "C" void __DSP_boot_task_HLE(CpuContext* ctx)
{
    const uint32_t task_ptr = ctx->gpr[3];
    AxDspHle::BootTask(task_ptr);
    RT_LOG(RT_TAG_AUDIO) << "__DSP_boot_task called: booted DSP task at 0x"
              << std::hex << task_ptr << std::dec << std::endl;
}

PPC_NATIVE_OVERRIDE_VOID(__DSP_boot_task, __DSP_boot_task_HLE, (CpuContext* ctx), (ctx));


extern "C" void AIInitDMA_HLE(uint32_t start_addr, uint32_t length)
{
    std::lock_guard<std::mutex> lock(g_ai.mutex);
    AdvanceDmaLocked();
    g_ai.dma.Configure(start_addr, length);
}

PPC_NATIVE_OVERRIDE_VOID(AIInitDMA, AIInitDMA_HLE, (uint32_t start_addr, uint32_t length), (start_addr, length));



// Returns the old callback pointer.
extern "C" uint32_t AIRegisterDMACallback_HLE(uint32_t callback)
{
    std::lock_guard<std::mutex> lock(g_ai.mutex);
    g_ai.loggedMissingCallback = false;
    RefreshDmaCallbackLocked();
    Memory::TryWrite32(GUEST_ADDRESS(AI::sDmaCallback), callback);
    return std::exchange(g_ai.callback.address, callback);
}
PPC_NATIVE_OVERRIDE(AIRegisterDMACallback, AIRegisterDMACallback_HLE, uint32_t, (uint32_t callback), (callback));

// AIStartDMA toggles the AI DMA control register on hardware. Keep the guest-visible
// DMA state here and let the VI tick advance the hardware boundary.
extern "C" void AIStartDMA_HLE()
{
    uint32_t rate;
    {
        std::lock_guard<std::mutex> lock(g_ai.mutex);
        rate = RefreshDmaRateLocked();
        if (!g_ai.dma.enabled) ConsumeAudioPollDeltaMicros();
        g_ai.dma.Start();
    }
    if (!EnsureAudioBackend(rate)) {
        ReportAudioProblem("AIStartDMA", "audio backend init failed");
    }
}

PPC_NATIVE_OVERRIDE_VOID(AIStartDMA, AIStartDMA_HLE, (), ());

extern "C" void AIStopDMA_HLE()
{
    std::lock_guard<std::mutex> lock(g_ai.mutex);
    AdvanceDmaLocked();
    g_ai.dma.Stop();
}
PPC_NATIVE_OVERRIDE_VOID(AIStopDMA, AIStopDMA_HLE, (), ());

extern "C" uint32_t AIGetDMAEnableFlag_HLE()
{
    std::lock_guard<std::mutex> lock(g_ai.mutex);
    return g_ai.dma.enabled ? 1u : 0u;
}
PPC_NATIVE_OVERRIDE(AIGetDMAEnableFlag, AIGetDMAEnableFlag_HLE, uint32_t, (), ());

extern "C" uint32_t AIGetDMABytesLeft_HLE()
{
    {
        std::lock_guard<std::mutex> lock(g_ai.mutex);
        if (!g_ai.dma.enabled) return g_ai.dma.BytesLeft();
        // a guest can spin on this register without ever entering the scheduler.
        AdvanceDmaLocked();
        if (g_ai.tickActive || (!g_ai.dma.startPending && !g_ai.dma.completed && !g_ai.dma.interruptPending)) {
            return g_ai.dma.BytesLeft();
        }
    }
    Audio_HLE_PollDeferred();
    std::lock_guard<std::mutex> lock(g_ai.mutex);
    return g_ai.dma.BytesLeft();
}
PPC_NATIVE_OVERRIDE(AIGetDMABytesLeft, AIGetDMABytesLeft_HLE, uint32_t, (), ());

extern "C" uint32_t AIGetDMAStartAddr_HLE()
{
    std::lock_guard<std::mutex> lock(g_ai.mutex);
    return g_ai.dma.programmed.startAddr;
}
PPC_NATIVE_OVERRIDE(AIGetDMAStartAddr, AIGetDMAStartAddr_HLE, uint32_t, (), ());

extern "C" uint32_t AIGetDMALength_HLE()
{
    std::lock_guard<std::mutex> lock(g_ai.mutex);
    return g_ai.dma.programmed.length;
}
PPC_NATIVE_OVERRIDE(AIGetDMALength, AIGetDMALength_HLE, uint32_t, (), ());

extern "C" void AISetDSPSampleRate_HLE(uint32_t rate)
{
    std::lock_guard<std::mutex> lock(g_ai.mutex);
    const uint32_t control = Memory::Read32(kAIControl) & ~AIDma::RateBit;
    WriteAIControlLocked(rate == 0 ? control | AIDma::RateBit : control);
}
PPC_NATIVE_OVERRIDE_VOID(AISetDSPSampleRate, AISetDSPSampleRate_HLE, (uint32_t rate), (rate));

extern "C" uint32_t AIGetDSPSampleRate_HLE()
{
    std::lock_guard<std::mutex> lock(g_ai.mutex);
    // SDK AIGetDSPSampleRate returns AIDFR^1: 0 for 32 kHz, 1 for 48 kHz.
    return (RefreshDmaRateLocked() == 48000u) ? 1u : 0u;
}
PPC_NATIVE_OVERRIDE(AIGetDSPSampleRate, AIGetDSPSampleRate_HLE, uint32_t, (), ());

extern "C" void DSPSendMailToDSP_HLE(uint32_t mail)
{
    AxDspHle::SendMailToDSP(mail);
}
PPC_NATIVE_OVERRIDE_VOID(DSPSendMailToDSP, DSPSendMailToDSP_HLE, (uint32_t mail), (mail));

extern "C" uint32_t DSPCheckMailToDSP_HLE()
{
    return AxDspHle::CheckMailToDSP();
}
PPC_NATIVE_OVERRIDE(DSPCheckMailToDSP, DSPCheckMailToDSP_HLE, uint32_t, (), ());

extern "C" uint32_t DSPCheckMailFromDSP_HLE()
{
    return AxDspHle::CheckMailFromDSP();
}
REGISTER_NATIVE_FUNCTION(DSPCheckMailFromDSP, DSPCheckMailFromDSP_HLE);

extern "C" uint32_t DSPReadMailFromDSP_HLE()
{
    return AxDspHle::ReadMailFromDSP();
}
REGISTER_NATIVE_FUNCTION(DSPReadMailFromDSP, DSPReadMailFromDSP_HLE);

extern "C" void DSPAssertInt_HLE()
{
    AxDspHle::AssertInterrupt();
}
PPC_NATIVE_OVERRIDE_VOID(DSPAssertInt, DSPAssertInt_HLE, (), ());

extern "C" void DSPAssertTask_HLE(CpuContext* ctx)
{
    if (AxDspHle::UsesDspProgram()) GUEST_NEXT(DSPAssertTask)(ctx);
    else ctx->gpr[3] = AxDspHle::AssertTask(ctx->gpr[3]);
}
REGISTER_NATIVE_WRAPPER_AS(DSPAssertTask, DSPAssertTask_HLE);

void Audio_HLE_Tick(CpuContext* ctx, uint32_t deltaMicros)
{
    std::optional<AIDma::Transfer> block;
    const bool mixing = AxDspHle::MixWorkerBusy();
    const bool dspPending = AxDspHle::HasDeferredCallbacks(deltaMicros);
    {
        std::lock_guard<std::mutex> lock(g_ai.mutex);
        if (!g_ai.dma.enabled && !dspPending) return;
        RefreshDmaRateLocked();
        block = g_ai.dma.Poll(deltaMicros, mixing, g_ai.tickActive);
        if (g_ai.tickActive) return;
        if (!block && (!dspPending || mixing) &&
            (!g_ai.dma.interruptPending || OS_HLE_InterruptMasked(kInterruptMaskDspAi))) return;
        g_ai.tickActive = true;
    }

    struct ActiveTickReset {
        ~ActiveTickReset()
        {
            std::lock_guard<std::mutex> lock(g_ai.mutex);
            g_ai.tickActive = false;
        }
    } activeTickReset;

    CpuContext* cpu = ctx ? ctx : &GetPersistentCpuContext();
    CpuContextScope scope(cpu);

    // publish the mix and aux buffers before the backend or guest callback reads them.
    AxDspHle::JoinMixWorker();

    if (block && !EnsureAudioBackend(block->sampleRate)) {
        std::lock_guard<std::mutex> lock(g_ai.mutex);
        if (!g_ai.loggedBackendFailure) {
            g_ai.loggedBackendFailure = true;
            ReportAudioProblem("Audio", "audio backend unavailable; dropping samples");
        }
    } else if (block && block->length && !PushAudioBlock(block->startAddr, block->length)) {
        std::lock_guard<std::mutex> lock(g_ai.mutex);
        if (!g_ai.loggedAccessFailure) {
            g_ai.loggedAccessFailure = true;
            ReportAudioProblem("Audio", "failed to submit DMA buffer; dropping samples");
        }
    }

    // finish the previous dsp task before the next ai callback submits more work.
    if (dspPending && !AxDspHle::UsesDspProgram()) AxDspHle::ServiceDeferredCallbacks();
    uint32_t callback, callbackStack;
    {
        std::lock_guard<std::mutex> lock(g_ai.mutex);
        const bool masked = !OS_HLE_InterruptsEnabled() || OS_HLE_InterruptMasked(kInterruptMaskDspAi);
        if (!g_ai.dma.TakeInterrupt(masked)) return;
        RefreshDmaCallbackLocked();
        callback = g_ai.callback.address;
        callbackStack = g_ai.callback.stack;
    }
    if (callback != 0) {
        const auto* info = TranslatedFunctionRegistry::FindByAddressPtr(callback);
        if (!info || !info->rawCpuInvoker) {
            std::lock_guard<std::mutex> lock(g_ai.mutex);
            if (!g_ai.loggedMissingCallback) {
                g_ai.loggedMissingCallback = true;
                ReportAudioProblem("Audio", "AI DMA callback not registered; skipping");
            }
        } else {
            InvokeAudioInterrupt(callback, callbackStack, 0);
        }
    } else if (!IsGuestSymbolKnown(GUEST_ADDRESS(AI::sDmaCallback))) {
        // the callback is somewhere only the game's own handler knows
        HardwareRegisters::Raise(HardwareRegisters::kDspAiInterrupt);
    }
}

namespace {

// Wall-clock delta since the previous poll, from whichever pump ran it. All
// pumps live on the guest thread, so the one thread_local cursor is shared and
// no interval is ever counted twice or dropped between them.
uint32_t ConsumeAudioPollDeltaMicros()
{
    using Clock = std::chrono::steady_clock;
    static thread_local Clock::time_point lastPoll = Clock::now();

    // even a zero delta can service a block left over from an earlier poll.
    const Clock::time_point now = Clock::now();
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(now - lastPoll);
    if (elapsed.count() < 0 || elapsed > kMaxCatchUp) {
        lastPoll = now;
        return elapsed.count() < 0 ? 0 : kMaxCatchUp.count();
    }
    // Keep the sub-microsecond remainder for the next poll.
    lastPoll += elapsed;
    return static_cast<uint32_t>(elapsed.count());
}

} // namespace

void Audio_HLE_Poll(CpuContext* ctx)
{
    if (g_gameHooks.tickAudio) {
        g_gameHooks.tickAudio();
    }
    Audio_HLE_Tick(ctx, ConsumeAudioPollDeltaMicros());
    CpuContextScope scope(ctx ? ctx : &GetPersistentCpuContext());
    HardwareRegisters::ServiceInterrupts();
}

void Audio_HLE_PollDeferred()
{
    if (!OS_HLE_InterruptsEnabled()) {
        // Leave the elapsed interval unconsumed so the next poll still sees it.
        return;
    }

    Audio_HLE_Tick(TryGetCpuContext(), ConsumeAudioPollDeltaMicros());
    HardwareRegisters::ServiceInterrupts();
}
