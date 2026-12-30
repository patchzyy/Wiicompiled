#include "abi_bridge.h"
#include "fiber_manager.h"
#include "hle/os/os_internal.h"
#include "hle_stubs.h"
#include "memory_slow_test_support.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <iterator>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <unordered_map>

namespace {
constexpr uint32_t kThread = 0x80001000;
constexpr uint32_t kWork512 = 0x80002000;
constexpr uint32_t kWork672 = 0x80002100;
constexpr uint32_t kDecode = 0x80003000;
constexpr uint32_t kStackTop = 0x80008000;
constexpr uint32_t kStackPointer = kStackTop - 8;
constexpr uint32_t kCacheEnabled = 0xB00F0000;
constexpr uint32_t kCacheDisabled = 0xA00F0000;
constexpr std::string_view kHelpers[] = {
    "__THPReadFrameHeader", "__THPReadScaneHeader", "__THPReadQuantizationTable",
    "__THPReadHuffmanTableSpecification", "__THPPrepBitStream", "__THPDecompressYUV",
    "__THPDecompressiMCURow512x448", "__THPDecompressiMCURow640x480", "__THPDecompressiMCURowNxN",
    "__THPInverseDCTNoYPos", "__THPInverseDCTY8", "__THPHuffDecodeDCTCompY",
    "__THPHuffDecodeDCTCompU", "__THPHuffDecodeDCTCompV",
    "DCZeroRange", "LCStoreData", "LCStoreBlocks", "LCQueueWait", "PPCMfhid2",
};
constexpr std::array kDecodeArgs{0x81000000u, 0x81100000u, 0x81200000u, 0x81300000u, 0x81400000u};
constexpr std::array kRowSizes{0x2800u, 0xA00u, 0xA00u};
const auto guestThread = std::this_thread::get_id();
using Words = std::unordered_map<uint32_t, uint32_t>;
Words words, observed, before;
size_t dmaCount = 0;
bool ranOnWorker = false;
bool privateMapped = true;
bool canPark = true;
enum class DecodeExit { Return, BadScan, Fault, Cancel };
DecodeExit decodeExit = DecodeExit::Return;
uint32_t work672 = kWork672;

uint32_t TestSymbol(std::string_view name)
{
    if (name == "THPVideoDecode") return kDecode;
    if (name == "THP::sVideoDecodeThread") return kThread;
    if (name == "THP::sLockedCacheY") return kWork512;
    if (name == "THP::sLockedCacheU") return work672;
    for (uint32_t i = 0; i < std::size(kHelpers); ++i) {
        if (name == kHelpers[i]) return 0x80004000 + i * 4;
    }
    return kMissingGuestSymbols;
}

void Require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}
} // namespace

#undef GUEST_ADDRESS_OF
#define GUEST_ADDRESS_OF(name) TestSymbol(name)
#include "../src/hle/thp_decode.cpp"

bool Memory::Contains(uint32_t address, size_t length)
{
    if (address == 0xE0010000 && length == 0x4000) return privateMapped;
    return length == 4 && words.contains(address);
}

uint32_t MemoryInline::Read32Slow(uint32_t address)
{
    if (address == kOSCurrentContextAddr) return kThread;
    if (address == kSchedulerIdleFlagAddr || address == kThread + kThreadSuspendOffset) return 0;
    if (address == kThread + kThreadStackBaseOffset) return kStackTop;
    if (address == kThread + kThreadStackEndOffset) return kStackTop - 0x1000;
    Require(words.contains(address), "optional thp probe reached the unmapped read diagnostics");
    return words.at(address);
}
uint16_t MemoryInline::Read16Slow(uint32_t address)
{
    Require(address == kThread + kThreadStateOffset, "unexpected thread read");
    return kThreadStateRunning;
}
void MemoryInline::Write16Slow(uint32_t, uint16_t) { std::abort(); }
void MemoryInline::Write32Slow(uint32_t address, uint32_t value) { words.at(address) = value; }

bool OS_HLE_InterruptsEnabled() noexcept { return canPark; }
bool Fiber::GuestFiberManager::IsInitialized() { return true; }
uint32_t Fiber::GuestFiberManager::GetCurrentGuestThread() { return kThread; }
bool Fiber::GuestFiberManager::HasFiber(uint32_t) { return true; }
bool Fiber::GuestFiberManager::IsTerminated(uint32_t) { return false; }
void Fiber::GuestFiberManager::ResumeGuestThread(uint32_t) { std::abort(); }
// model another fiber disabling the locked cache while the decoder is parked.
extern "C" void OSSuspendThread_HLE(CpuContext* cpu)
{
    cpu->hid2 = kCacheDisabled;
    if (decodeExit == DecodeExit::Cancel) OsHostCall::RetireForCancel(cpu->gpr[3]);
}
extern "C" void OSResumeThread_HLE(CpuContext*) { std::abort(); }

extern "C" void GxNotifyGuestCacheOp(uint32_t, uint32_t, bool) {}
extern "C" void GxNotifyGuestRamDmaWrite(uint32_t address, uint32_t size)
{
    Require(std::this_thread::get_id() == guestThread, "worker notified gx directly");
    Require(words == before, "dma notification preceded tile restoration");
    Require(dmaCount < kRowSizes.size() && address == kDecodeArgs[1 + dmaCount] &&
            size == kRowSizes[dmaCount], "wrong yuv dma order or extent");
    ++dmaCount;
}

extern "C" void DumpHostStackTraceForRuntimeHelper() {}
void MarkFatalErrorReported() {}
void SetRuntimeExitCode(int) {}
void ShowRuntimeFatalPopup(std::string_view, std::string_view) noexcept { std::abort(); }
std::string SystemBridge::NullDereferenceNote() { return {}; }
void RuntimeCrash::WriteCrashArtifacts(std::string_view, std::string_view, const uint32_t*) noexcept {}
void RuntimeCrash::FatalMissingGuestTarget(uint32_t, CpuContext*) noexcept { std::abort(); }

namespace {
struct DecodeFault {};

void Decode(CpuContext* cpu)
{
    Require(cpu->gpr[1] == kStackPointer, "decoder received the parked stack pointer");
    Require(cpu->hid2 == kCacheEnabled, "decoder lost the original locked cache state");
    Require(std::equal(kDecodeArgs.begin(), kDecodeArgs.end(), cpu->gpr + 3), "changed frame or buffer address");
    Require(observed.empty(), "decoded the same frame twice");
    ranOnWorker = std::this_thread::get_id() != guestThread;
    observed = words;
    if (decodeExit == DecodeExit::BadScan) {
        cpu->gpr[3] = 15; // missing huffman table, before any yuv stores
        return;
    }
    for (size_t i = 0; i < kRowSizes.size(); ++i) {
        OsHostCall::NotifyGuestRamDmaWrite(cpu->gpr[4 + i], kRowSizes[i]);
    }
    if (decodeExit == DecodeExit::Fault) throw DecodeFault{};
    cpu->gpr[3] = 0;
}

Words TileTables(uint32_t base)
{
    return {{kOSRunningContextAddr, kThread},
            {kWork512, base}, {kWork512 + 4, base + 0x2000}, {kWork512 + 8, base + 0x2800},
            {kWork672, base}, {kWork672 + 4, base + 0x2A00}, {kWork672 + 8, base + 0x3480}};
}

void CheckDecode(bool usePrivate, DecodeExit exitMode = DecodeExit::Return)
{
    decodeExit = exitMode;
    before = words;
    dmaCount = 0;
    CpuContext& cpu = GetPersistentCpuContext();
    cpu.gpr[1] = kStackPointer;
    cpu.hid2 = kCacheEnabled;
    std::copy(kDecodeArgs.begin(), kDecodeArgs.end(), cpu.gpr + 3);
    observed.clear();
    try {
        InvokeDirectCpu<kDecode>(&cpu);
        Require(exitMode != DecodeExit::Fault, "lost decoder fault");
        const uint32_t status = exitMode == DecodeExit::BadScan ? 15u : 0u;
        Require(cpu.gpr[3] == (exitMode == DecodeExit::Cancel ? kThread : status), "wrong decoder status");
    } catch (const DecodeFault&) {
        Require(exitMode == DecodeExit::Fault, "unexpected decode fault");
    }
    if (exitMode != DecodeExit::Cancel) Require(cpu.gpr[1] == kStackPointer, "lost decoder stack pointer");
    Require(cpu.hid2 == (usePrivate ? kCacheDisabled : kCacheEnabled), "restored stale hid2");
    Require(ranOnWorker == usePrivate, "wrong decode thread");
    Require(dmaCount == (exitMode == DecodeExit::BadScan ? 0 : kRowSizes.size()), "wrong yuv dma count");
    Require(observed == (usePrivate ? TileTables(0xE0010000) : before), "wrong decode tile pointers");
    Require(words == before, "decode leaked tile pointers");
}
} // namespace

int main(int argc, char** argv)
{
    const std::string_view scenario = argc > 1 ? argv[1] : "base";
    REGISTER_TRANSLATED_FUNCTION(THPVideoDecode, Decode);
    for (const auto name : kHelpers) {
        if (scenario == "missing" && name == "__THPReadHuffmanTableSpecification") continue;
        TranslatedFunctionInfo helper;
        helper.address = TestSymbol(name);
        helper.name = name.data();
        if (name == "DCZeroRange" || name.starts_with("LC")) helper.kind = FunctionKind::Native;
        helper.rawCpuInvoker = [](CpuContext*) { std::abort(); };
        TranslatedFunctionRegistry::Register(helper);
        if (scenario == "mod" && name == "__THPDecompressiMCURowNxN") {
            helper.kind = FunctionKind::ModTranslated;
            TranslatedFunctionRegistry::Register(helper);
        }
    }
    TranslatedFunctionRegistry::Finalize();

    words = TileTables(0xE0000000);
    if (scenario != "base") {
        CheckDecode(false);
        return 0;
    }
    CheckDecode(true);
    CheckDecode(true, DecodeExit::BadScan);
    CheckDecode(true, DecodeExit::Fault);
    CheckDecode(true, DecodeExit::Cancel);
    CheckDecode(true);
    canPark = false;
    CheckDecode(false);
    canPark = true;
    work672 = kMissingGuestSymbols;
    CheckDecode(false);
    work672 = kWork672;
    privateMapped = false;
    CheckDecode(false);
    privateMapped = true;
    // older decoders reserve 640 pixels per row instead of 672.
    words[kWork672 + 4] = 0xE0002800;
    words[kWork672 + 8] = 0xE0003200;
    CheckDecode(false);
    words = TileTables(0xE0000000);
    for (const auto& [address, value] : TileTables(0xE0000000)) {
        words.erase(address);
        CheckDecode(false);
        words[address] = value + 4;
        CheckDecode(false);
        words[address] = value;
    }
    CheckDecode(true);
    OsHostCall::Shutdown();
}
