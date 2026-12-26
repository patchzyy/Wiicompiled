// Boot/init hooks, OSFatal, and assorted hardware-init stubs.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>

#include "game_info.h"
#include "abi_bridge.h"
#include "memory.h"
#include "hle_stubs.h"
#include "ppc_runtime.h"
#include "recomp_mod_loader.h"
#include "runtime_log.h"
#include "system_bridge.h"
#include "guest_function_imports.h"

extern "C" void OSInitAlarm_RecompModLateInit_HLE(CpuContext* ctx) {
    GUEST_FUNC(OS::__ThreadInit)(ctx);
}

REGISTER_NATIVE_FUNCTION_AS(OS::__ThreadInit, OSInitAlarm_RecompModLateInit_HLE);

extern "C" void StaticRProlog_RecompModInit(CpuContext* ctx) {
    RecompMod::RunMemoryInitializers();
    GUEST_FUNC(RelProlog)(ctx);
    RecompMod::RunPostRelInitializers();
}

REGISTER_NATIVE_FUNCTION_AS(RelProlog, StaticRProlog_RecompModInit);

namespace {
std::string ReadGuestCStringLimited(uint32_t address, size_t limit = 4096) {
    if (address == 0) {
        return "<null>";
    }

    std::string text;
    text.reserve(128);
    for (size_t i = 0; i < limit; ++i) {
        const uint8_t ch = Memory::Read8(address + static_cast<uint32_t>(i));
        if (ch == 0) {
            return text;
        }
        text.push_back(static_cast<char>(ch));
    }
    text += "<unterminated>";
    return text;
}
}

extern "C" void OSFatal_HLE(CpuContext* ctx) {
    const uint32_t fg = ctx ? ctx->gpr[3] : 0;
    const uint32_t bg = ctx ? ctx->gpr[4] : 0;
    const uint32_t messagePtr = ctx ? ctx->gpr[5] : 0;
    RT_LOG(RT_TAG_OS) << "OS::Fatal called fg=0x" << std::hex << fg
              << " bg=0x" << bg
              << " message=0x" << messagePtr
              << std::dec << " '" << ReadGuestCStringLimited(messagePtr) << "'" << std::endl;
    if (ctx) {
        SystemBridge::DumpCpuState(ctx);
    }
    const std::string guestMessage = ReadGuestCStringLimited(messagePtr);
    const std::string details =
        guestMessage.empty() ? std::string("OS::Fatal was called without a message.") : guestMessage;
    // MarkFatalErrorReported below suppresses the atexit reporter, so this path
    // has to write its own artifacts or the run folder gets nothing.
    RuntimeCrash::WriteCrashArtifacts("osfatal", details);
    SetRuntimeExitCode(EXIT_FAILURE);
    ShowRuntimeFatalPopup("the guest operating system reported a fatal error", details);
    MarkFatalErrorReported();
    std::exit(EXIT_FAILURE);
}

REGISTER_NATIVE_FUNCTION_AS(OS::Fatal, OSFatal_HLE);

extern "C" void GKI_delay_HLE()
{
    // The guest's GKI_delay is empty: BTA_Init spins on it while the Bluetooth
    // module answers through IPC interrupts and the 2 ms BTU alarm. Service both
    // here and let the wall clock advance.
    OS_HLE_ProcessAlarms(32);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

PPC_NATIVE_OVERRIDE_VOID(GKI_delay, GKI_delay_HLE, (), ());

// Serial Interface (SI) - GameCube controller ports; stubbed since we don't emulate the MMIO.

// SIInit: skips MMIO setup at 0xCD006434 and controller detection.
extern "C" void SIInit_HLE()
{
    RT_LOG(RT_TAG_OS) << "SIInit_HLE called: skipping MMIO register setup and controller detection" << std::endl;
}

// SISetSamplingRate: ignored, we don't emulate SI polling timing.
extern "C" void HLE_SISetSamplingRate(uint32_t msec)
{
    RT_LOG(RT_TAG_OS) << "HLE_SISetSamplingRate called: msec=" << msec << ": Stubbed success." << std::endl;
}

// Video Interface (VI) - TV output.

// VIGetTvFormat: CRITICAL, must report the game's own TV format or it
// misbehaves/panics.
extern "C" uint32_t HLE_VIGetTvFormat()
{
    // VI_NTSC = 0, VI_PAL = 1, VI_MPAL = 2
    RT_LOG(RT_TAG_OS) << "HLE_VIGetTvFormat called: returning " << ConsoleRegionOf(kGame.RegionLetter()).tvFormat
                      << std::endl;
    return ConsoleRegionOf(kGame.RegionLetter()).tvFormat;
}

REGISTER_NATIVE_FUNCTION(SIInit, SIInit_HLE);
PPC_NATIVE_OVERRIDE_VOID(SISetSamplingRate, HLE_SISetSamplingRate, (uint32_t msec), (msec));

// OS____InitMemoryProtection: real version touches MMU/MMIO we don't emulate;
// no-op and return success so boot doesn't stall.
extern "C" uint32_t OS____InitMemoryProtection_HLE(uint32_t r3, uint32_t r4, uint32_t r5, uint32_t r6, uint32_t r7, uint32_t r8)
{
    RT_LOG(RT_TAG_OS) << "OS____InitMemoryProtection_HLE called (stubbed): r3=0x" << std::hex << r3 << std::dec << std::endl;

    return 0;
}

PPC_NATIVE_OVERRIDE(OS::__InitMemoryProtection, OS____InitMemoryProtection_HLE, uint32_t, (uint32_t r3, uint32_t r4, uint32_t r5, uint32_t r6, uint32_t r7, uint32_t r8), (r3, r4, r5, r6, r7, r8));

// OSGetConsoleType: standard Wii = 0x12, NDEV (expanded MEM2) = 0x10000012;
// MKWii uses the NDEV result to enable its extra-memory heap path.
extern "C" uint32_t OS__GetConsoleType(uint32_t /*r4*/, uint32_t /*r5*/, uint32_t /*r6*/,
                                                uint32_t /*r7*/, uint32_t /*r8*/, uint32_t /*r31*/)
{
    constexpr uint32_t kRetailMem2Size = 64u * 1024u * 1024u;
    const uint32_t physicalMem2Size = Memory::Read32(0x80003118u);
    const uint32_t consoleType =
        physicalMem2Size == kRetailMem2Size ? 0x00000012u : 0x10000012u;
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true)) {
        RT_LOG(RT_TAG_OS) << "OSGetConsoleType: MEM2="
                  << (physicalMem2Size / (1024u * 1024u))
                  << " MB, returning 0x" << std::hex << consoleType << std::dec << std::endl;
    }
    return consoleType;
}

// Register the function
PPC_NATIVE_OVERRIDE(OS::GetConsoleType, OS__GetConsoleType, uint32_t, (uint32_t r4, uint32_t r5, uint32_t r6, uint32_t r7, uint32_t r8, uint32_t r31), (r4, r5, r6, r7, r8, r31));

// OSGetResetCode: real version reads MMIO 0xCC003024; we always report
// Cold Boot (0).
extern "C" uint32_t OSGetResetCode_HLE()
{
    // Log occasionally just to track boot flow
    static bool logged = false;
    if (!logged) {
        RT_LOG(RT_TAG_OS) << "OSGetResetCode_HLE called: returning 0 (Cold Boot)" << std::endl;
        logged = true;
    }
    return 0; 
}

// Register the function
PPC_NATIVE_OVERRIDE(OS::GetResetCode, OSGetResetCode_HLE, uint32_t, (), ());

// __OSInitSTM: real version opens /dev/stm/* handles. We stub it by writing
// fake handles and the success flag into the SDA (r13) block so OSResetSystem's checks pass.
extern "C" uint32_t __OSInitSTM_HLE(CpuContext* ctx)
{
    CpuContext* cpu = ctx ? ctx : &GetPersistentCpuContext();
    if (!cpu) return 0;

    RT_LOG(RT_TAG_OS) << "__OSInitSTM_HLE called: initializing STM state" << std::endl;

    // STM_Initialized, /dev/stm/immediate and /dev/stm/eventhook.
    const uint32_t kStmInitializedAddr = GUEST_ADDRESS(STM::sInitialized);
    const uint32_t kStmImmediateHandleAddr = GUEST_ADDRESS(STM::sImmediateHandle);
    const uint32_t kStmEventHookHandleAddr = GUEST_ADDRESS(STM::sEventHookHandle);

    try {
        // Mark STM as initialized
        ::Memory::Write32(kStmInitializedAddr, 1);

        // Fake non-zero handles so callers' zero-checks pass.
        ::Memory::Write32(kStmImmediateHandleAddr, 0x00535401); // "ST\x01"
        ::Memory::Write32(kStmEventHookHandleAddr, 0x00535402); // "ST\x02"

        // Default Power/Reset callback pointers are left unset; safe since we never fire
        // the STM hardware interrupt that would invoke them.
    } catch (const ::Memory::AccessViolation& e) {
        RT_LOG(RT_TAG_OS) << "__OSInitSTM: Failed to write STM state to SDA @ 0x"
                  << std::hex << e.address() << std::dec << " (" << e.reason() << ")" << std::endl;
        return 0; // Return failure
    }

    // Return 1 (success)
    return 1;
}

// Register the function
PPC_NATIVE_OVERRIDE(OS::__InitSTM, __OSInitSTM_HLE, uint32_t, (CpuContext* ctx), (ctx));


extern "C" void OS____PSInit()
{
    RT_LOG(RT_TAG_OS) << "OS____PSInit called (stubbed)" << std::endl;
}

PPC_NATIVE_OVERRIDE_VOID(OS::__PSInit, OS____PSInit, (), ());



extern "C" void __init_hardware()
{
    RT_LOG(RT_TAG_OS) << "__init_hardware called (stubbed)" << std::endl;
}

PPC_NATIVE_OVERRIDE_VOID(__init_hardware,__init_hardware, (), ());


// PPC SPR (Special Purpose Register) access stubs; these registers don't exist on x86 so
// each one just logs and no-ops.

// Each PPC_NATIVE_OVERRIDE_VOID line stays written out per stub (not looped) because the
// translator text-scans them to decide which addresses to skip translating.
#define PPC_SPR_STUB_BODY(name, message) \
    extern "C" void name() { RT_LOG(RT_TAG_OS) << message << std::endl; }

PPC_SPR_STUB_BODY(PPCMfhid0_HLE, "PPCMfhid0 called (stubbed) - Move From HID0")
PPC_NATIVE_OVERRIDE_VOID(PPCMfhid0, PPCMfhid0_HLE, (), ());

PPC_SPR_STUB_BODY(PPCMthid0_HLE, "PPCMthid0 called (stubbed) - Move To HID0")
PPC_NATIVE_OVERRIDE_VOID(PPCMthid0, PPCMthid0_HLE, (), ());

extern "C" void PPCMtdec_HLE()
{
    static std::atomic<int> logCount{0};
    if (logCount.fetch_add(1) < 4) {
        RT_LOG(RT_TAG_OS) << "PPCMtdec called (stubbed) - Move To Decrementer" << std::endl;
    }
    // We don't simulate decrementer exceptions, so pump due alarms here instead. Capped at
    // 32, not 1: a single alarm let unrelated periodic alarms backlog and delay
    // AsyncDisplay's pacing alarm by multiple retraces.
    OS_HLE_ProcessAlarms(32);
}
PPC_NATIVE_OVERRIDE_VOID(PPCMtdec, PPCMtdec_HLE, (), ());

extern "C" void PPCSync()
{
    // PowerPC `sync`. Translated guest code runs on one host thread at a time
    // and the runtime's own cross-thread state uses C++ atomics, so there is no
    // guest-visible reordering for this barrier to prevent.
}
PPC_NATIVE_OVERRIDE_VOID(PPCSync, PPCSync, (), ());

PPC_SPR_STUB_BODY(PPCMtmmcr0_HLE, "PPCMtmmcr0 called (stubbed) - Move To MMCR0")
PPC_NATIVE_OVERRIDE_VOID(PPCMtmmcr0, PPCMtmmcr0_HLE, (), ());

PPC_SPR_STUB_BODY(PPCMtmmcr1_HLE, "PPCMtmmcr1 called (stubbed) - Move To MMCR1")
PPC_NATIVE_OVERRIDE_VOID(PPCMtmmcr1, PPCMtmmcr1_HLE, (), ());

PPC_SPR_STUB_BODY(PPCMtpmc1_HLE, "PPCMtpmc1 called (stubbed) - Move To PMC1")
PPC_NATIVE_OVERRIDE_VOID(PPCMtpmc1, PPCMtpmc1_HLE, (), ());

PPC_SPR_STUB_BODY(PPCMtpmc2_HLE, "PPCMtpmc2 called (stubbed) - Move To PMC2")
PPC_NATIVE_OVERRIDE_VOID(PPCMtpmc2, PPCMtpmc2_HLE, (), ());

PPC_SPR_STUB_BODY(PPCMtpmc3_HLE, "PPCMtpmc3 called (stubbed) - Move To PMC3")
PPC_NATIVE_OVERRIDE_VOID(PPCMtpmc3, PPCMtpmc3_HLE, (), ());

PPC_SPR_STUB_BODY(PPCMtpmc4_HLE, "PPCMtpmc4 called (stubbed) - Move To PMC4")
PPC_NATIVE_OVERRIDE_VOID(PPCMtpmc4, PPCMtpmc4_HLE, (), ());

extern "C" uint32_t PPCMfhid2_impl()
{
    if (CpuContext* cpu = TryGetCpuContext()) {
        if (cpu->hid2 == 0) {
            cpu->hid2 = 0x10000000u;
        }
        return cpu->hid2;
    }
    return 0x10000000u;
}
// Register the function using a return-value stub
extern "C" void PPCMfhid2_HLE(CpuContext* ctx)
{
    ctx->gpr[3] = PPCMfhid2_impl();
}
REGISTER_TRANSLATED_FUNCTION(PPCMfhid2, PPCMfhid2_HLE);

extern "C" void PPCMthid2_HLE(CpuContext* ctx)
{
    CpuContext* cpu = ctx ? ctx : &GetPersistentCpuContext();
    cpu->hid2 = cpu->gpr[3];

    static std::atomic<int> logCount{0};
    if (logCount.fetch_add(1) < 4) {
        RT_LOG(RT_TAG_OS) << "PPCMthid2 set HID2=0x" << std::hex << cpu->hid2 << std::dec << std::endl;
    }
}
PPC_NATIVE_OVERRIDE_VOID(PPCMthid2, PPCMthid2_HLE, (CpuContext* ctx), (ctx));

PPC_SPR_STUB_BODY(PPCMfwpar_HLE,
                  "PPCMfwpar called (stubbed) - Move From Write Pipe Address Register")
PPC_NATIVE_OVERRIDE_VOID(PPCMfwpar, PPCMfwpar_HLE, (), ());

PPC_SPR_STUB_BODY(PPCMtwpar_HLE,
                  "PPCMtwpar called (stubbed) - Move To Write Pipe Address Register")
PPC_NATIVE_OVERRIDE_VOID(PPCMtwpar, PPCMtwpar_HLE, (), ());

PPC_SPR_STUB_BODY(PPCDisableSpeculation_HLE, "PPCDisableSpeculation called (stubbed)")
PPC_NATIVE_OVERRIDE_VOID(PPCDisableSpeculation, PPCDisableSpeculation_HLE, (), ());

PPC_SPR_STUB_BODY(PPCMthid4_HLE, "PPCMthid4 called (stubbed) - Move To HID4")
PPC_NATIVE_OVERRIDE_VOID(PPCMthid4, PPCMthid4_HLE, (), ());
