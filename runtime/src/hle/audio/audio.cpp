#include "memory.h"
#include "guest_interrupt_context.h"
#include "hle_stubs.h"
#include "ppc_runtime.h"
#include "audio_backend.h"
#include "audio_dma_clock.h"
#include "ax_dsp.h"
#include "game_hooks.h"
#include "runtime_log.h"

#include <algorithm>
#include <cstdint>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <mutex>
#include <utility>
#include <vector>

namespace {
constexpr uint32_t kDefaultSampleRate = 32000u;
constexpr uint32_t kAudioChannels = 2u;
constexpr uint32_t kBytesPerSample = 2u;

constexpr std::chrono::microseconds kMaxCatchUp{AudioDmaClock::MaxCatchUpUs};

struct AIDmaState {
    std::mutex mutex;
    bool initialized = false;
    uint32_t startAddr = 0;
    uint32_t registerStartAddr = 0;
    uint32_t length = 0;
    uint32_t callback = 0;
    bool enabled = false;
    uint32_t sampleRate = kDefaultSampleRate;
    uint32_t bytesLeft = 0;
    AudioDmaClock clock;
    bool tickActive = false;
    bool loggedBackendFailure = false;
    bool loggedMissingCallback = false;
    bool loggedAccessFailure = false;
};

AIDmaState g_ai{};

void UpdateDmaBytesLeftLocked()
{
    const double bytes = g_ai.clock.Pending() * g_ai.sampleRate * kAudioChannels * kBytesPerSample;
    g_ai.bytesLeft = bytes < g_ai.length ? g_ai.length - static_cast<uint32_t>(bytes) : g_ai.length;
}

// Audio degradation is invisible to the player except as silence, so every
// notice below reaches stderr unconditionally. The ones that sit on the
// per-DMA-frame path keep their one-shot latch in g_ai.
void ReportAudioProblem(const char* who, const char* what) {
    RT_LOGF(RT_TAG_AUDIO, "%s: %s\n", who, what);
    std::fflush(stderr);
}

bool EnsureAudioBackend(uint32_t sampleRate) {
    return AudioBackend::Instance().Init(sampleRate, kAudioChannels);
}

uint32_t EncodeAIDmaStartRegister(uint32_t startAddr) {
    return startAddr & 0x1fffffe0u;
}

uint32_t EncodeAIDmaLengthRegister(uint32_t length) {
    return length & 0x000fffe0u;
}

bool PushAudioBlock(uint32_t startAddr, uint32_t length) {
    if (startAddr == 0 || length == 0) {
        return false;
    }
    const uint32_t bytes = length;
    const uint8_t* src = nullptr;
    try {
        src = static_cast<const uint8_t*>(Memory::GetPointer(startAddr, bytes));
    } catch (const Memory::AccessViolation&) {
        src = nullptr;
    }

    if (src) {
        return AudioBackend::Instance().PushWiiAiSamplesBE16(src, bytes);
    }

    const uint32_t sampleCount = bytes / kBytesPerSample;
    if (sampleCount == 0) {
        return false;
    }
    std::vector<int16_t> samples(sampleCount);
    try {
        for (uint32_t i = 0; i < sampleCount; ++i) {
            const uint32_t addr = startAddr + i * kBytesPerSample;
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

extern "C" void AIClockInit_HLE(uint32_t clock_mode)
{
    // clock_mode is unused: AID/DSP rate is controlled separately by AI state, and
    // treating it as a sample-rate switch would break Wii AX's normal 32 kHz cadence.
    (void)clock_mode;
    uint32_t rate = kDefaultSampleRate;
    {
        std::lock_guard<std::mutex> lock(g_ai.mutex);
        rate = g_ai.sampleRate;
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
    AxDspHle::Init();
    if (!EnsureAudioBackend(kDefaultSampleRate)) {
        ReportAudioProblem("__OSInitAudioSystem", "audio backend init failed");
    }
}

PPC_NATIVE_OVERRIDE_VOID(__OSInitAudioSystem, OSInitAudioSystem_HLE, (), ());

extern "C" void OSStopAudioSystem_HLE()
{
    {
        std::lock_guard<std::mutex> lock(g_ai.mutex);
        g_ai.enabled = false;
        g_ai.registerStartAddr = 0;
        g_ai.bytesLeft = 0;
        g_ai.clock = {};
    }
    AxDspHle::Stop();
}

PPC_NATIVE_OVERRIDE_VOID(__OSStopAudioSystem, OSStopAudioSystem_HLE, (), ());



// do NOT stub Audio__Manager__Init / Audio__Manager__InitSelf: they must
// run translated to init AudioHandleHolder::sInstance, or createSceneSoundManager NULL-vtable crashes.


extern "C" void AIInit_HLE(uint32_t /*callback_stack_switch*/)
{
    const uint32_t rate = kDefaultSampleRate;
    {
        std::lock_guard<std::mutex> lock(g_ai.mutex);
        g_ai.sampleRate = rate;
        if (!g_ai.initialized) {
            g_ai.initialized = true;
            g_ai.callback = 0;
            g_ai.loggedMissingCallback = false;
            g_ai.loggedAccessFailure = false;
        }
    }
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
    return g_ai.initialized ? 1u : 0u;
}
REGISTER_NATIVE_FUNCTION(AICheckInit, AICheckInit_HLE);



extern "C" void DSPInit_HLE()
{
    AxDspHle::Init();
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
    const uint32_t task_ptr = ctx->gpr[3];
    AxDspHle::AddTask(task_ptr);
    ctx->gpr[3] = task_ptr;
}
PPC_NATIVE_OVERRIDE_VOID(DSPAddTask, DSPAddTask_HLE, (CpuContext* ctx), (ctx));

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
    g_ai.startAddr = start_addr;
    g_ai.registerStartAddr = EncodeAIDmaStartRegister(start_addr);
    g_ai.length = EncodeAIDmaLengthRegister(length);
    g_ai.bytesLeft = g_ai.length;
}

PPC_NATIVE_OVERRIDE_VOID(AIInitDMA, AIInitDMA_HLE, (uint32_t start_addr, uint32_t length), (start_addr, length));



// Returns the old callback pointer.
extern "C" uint32_t AIRegisterDMACallback_HLE(uint32_t callback)
{
    std::lock_guard<std::mutex> lock(g_ai.mutex);
    g_ai.loggedMissingCallback = false;
    return std::exchange(g_ai.callback, callback);
}
PPC_NATIVE_OVERRIDE(AIRegisterDMACallback, AIRegisterDMACallback_HLE, uint32_t, (uint32_t callback), (callback));

// AIStartDMA toggles the AI DMA control register on hardware. Keep the guest-visible
// DMA state here and let the VI tick advance the hardware boundary.
extern "C" void AIStartDMA_HLE()
{
    const uint32_t rate = kDefaultSampleRate;
    {
        std::lock_guard<std::mutex> lock(g_ai.mutex);
        g_ai.sampleRate = rate;
        g_ai.enabled = true;
        g_ai.bytesLeft = g_ai.length;
    }
    if (!EnsureAudioBackend(rate)) {
        ReportAudioProblem("AIStartDMA", "audio backend init failed");
    }
}

PPC_NATIVE_OVERRIDE_VOID(AIStartDMA, AIStartDMA_HLE, (), ());

extern "C" uint32_t AIGetDMABytesLeft_HLE()
{
    std::lock_guard<std::mutex> lock(g_ai.mutex);
    return g_ai.bytesLeft;
}
PPC_NATIVE_OVERRIDE(AIGetDMABytesLeft, AIGetDMABytesLeft_HLE, uint32_t, (), ());

extern "C" uint32_t AIGetDMAStartAddr_HLE()
{
    std::lock_guard<std::mutex> lock(g_ai.mutex);
    return g_ai.registerStartAddr;
}
PPC_NATIVE_OVERRIDE(AIGetDMAStartAddr, AIGetDMAStartAddr_HLE, uint32_t, (), ());

extern "C" uint32_t AIGetDMALength_HLE()
{
    std::lock_guard<std::mutex> lock(g_ai.mutex);
    return g_ai.length;
}
PPC_NATIVE_OVERRIDE(AIGetDMALength, AIGetDMALength_HLE, uint32_t, (), ());

extern "C" uint32_t AIGetDSPSampleRate_HLE()
{
    std::lock_guard<std::mutex> lock(g_ai.mutex);
    // SDK AIGetDSPSampleRate returns AIDFR^1: 0 for 32 kHz, 1 for 48 kHz.
    return (g_ai.sampleRate == 48000u) ? 1u : 0u;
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

extern "C" uint32_t DSPAssertTask_HLE(uint32_t taskPtr)
{
    return AxDspHle::AssertTask(taskPtr);
}
PPC_NATIVE_OVERRIDE(DSPAssertTask, DSPAssertTask_HLE, uint32_t, (uint32_t taskPtr), (taskPtr));

void Audio_HLE_Tick(CpuContext* ctx, uint32_t deltaMicros)
{
    uint32_t startAddr, length, callback, sampleRate;
    const bool mixing = AxDspHle::MixWorkerBusy();
    {
        std::lock_guard<std::mutex> lock(g_ai.mutex);
        if (!g_ai.enabled || !g_ai.startAddr || !g_ai.length || !g_ai.sampleRate) {
            return;
        }
        startAddr = g_ai.startAddr;
        length = g_ai.length;
        callback = g_ai.callback;
        sampleRate = g_ai.sampleRate;
        const double bytesPerSecond = static_cast<double>(sampleRate) * kAudioChannels * kBytesPerSample;
        const double blockDuration = length / bytesPerSecond;
        // nested polls accrue time without reentering the active mix.
        if (!g_ai.clock.Poll(deltaMicros, blockDuration, mixing, g_ai.tickActive)) {
            if (!g_ai.tickActive) UpdateDmaBytesLeftLocked();
            return;
        }
        g_ai.tickActive = true;
        g_ai.bytesLeft = 0;
    }

    struct ActiveTickReset {
        ~ActiveTickReset()
        {
            std::lock_guard<std::mutex> lock(g_ai.mutex);
            g_ai.tickActive = false;
            if (g_ai.enabled) UpdateDmaBytesLeftLocked();
        }
    } activeTickReset;

    CpuContext* cpu = ctx ? ctx : &GetPersistentCpuContext();
    CpuContextScope scope(cpu);

    // publish the mix and aux buffers before the backend or guest callback reads them.
    AxDspHle::JoinMixWorker();

    if (!EnsureAudioBackend(sampleRate)) {
        std::lock_guard<std::mutex> lock(g_ai.mutex);
        if (!g_ai.loggedBackendFailure) {
            g_ai.loggedBackendFailure = true;
            ReportAudioProblem("Audio", "audio backend unavailable; dropping samples");
        }
    } else {
        const bool pushed = PushAudioBlock(startAddr, length);
        if (!pushed) {
            std::lock_guard<std::mutex> lock(g_ai.mutex);
            if (!g_ai.loggedAccessFailure) {
                g_ai.loggedAccessFailure = true;
                ReportAudioProblem("Audio", "failed to read DMA buffer; disabling audio DMA");
            }
            g_ai.enabled = false;
            return;
        }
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
            InvokeIndirectCpu(callback, cpu);
            AxDspHle::ServiceDeferredCallbacks();
        }
    }
}

namespace {

// Wall-clock delta since the previous poll, from whichever pump ran it. All
// pumps live on the guest thread, so the one thread_local cursor is shared and
// no interval is ever counted twice or dropped between them.
int64_t ConsumeAudioPollDeltaMicros()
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
    return elapsed.count();
}

} // namespace

void Audio_HLE_Poll(CpuContext* ctx)
{
    if (g_gameHooks.tickAudio) {
        g_gameHooks.tickAudio();
    }
    Audio_HLE_Tick(ctx, static_cast<uint32_t>(ConsumeAudioPollDeltaMicros()));
}

void Audio_HLE_PollDeferred()
{
    if (!OS_HLE_InterruptsEnabled()) {
        // Leave the elapsed interval unconsumed so the next poll still sees it.
        return;
    }

    GuestInterruptCallbackContext interrupt;
    CpuContext* cpu = interrupt.get();

    OS_HLE_BeginDeferredGuestCallbacks();
    try {
        Audio_HLE_Tick(cpu, static_cast<uint32_t>(ConsumeAudioPollDeltaMicros()));
    } catch (...) {
        OS_HLE_EndDeferredGuestCallbacks();
        throw;
    }
    OS_HLE_EndDeferredGuestCallbacks();
}
