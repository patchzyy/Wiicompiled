// closes guest memory while a function runs and logs what it does there.
#include "order.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <memory>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <csignal>
#include <sys/mman.h>
#include <ucontext.h>
#endif

// the function test's memory. the two functions that look at it during a run have to open it first
#define Changes ChangesOfOpen
#define Write WriteToOpen
#include "memory.cpp"
#undef Changes
#undef Write

extern "C" {
// the linker sends the plain names to __wrap_, see OrderBuilder in order.py
void* __real_memcpy(void* to, const void* from, size_t size);
void* __real_memmove(void* to, const void* from, size_t size);
void* __real_memset(void* to, int value, size_t size);
// without a use of the plain name there would be no __real_ one
__attribute__((used)) void* const volatile exam_plain_names[] = {
    reinterpret_cast<void*>(static_cast<void* (*)(void*, const void*, size_t)>(&memcpy)),
    reinterpret_cast<void*>(static_cast<void* (*)(void*, const void*, size_t)>(&memmove)),
    reinterpret_cast<void*>(static_cast<void* (*)(void*, int, size_t)>(&memset))};
}

namespace Exam {
namespace Memory {
namespace {
constexpr uint32_t kMostEntries = 1024;
constexpr uint32_t kSlots = 1u << 18; // for the instructions, never more than half full
constexpr uint64_t kTrapFlag = 0x100;

bool g_installed = false;
bool g_watching = false;
bool g_ours = false;    // the test itself is using guest memory
bool g_copying = false; // one call is, all it does is one entry
struct {
    uint64_t rip = 0; // 0: none
    uint64_t address;
    uint32_t instruction;
    bool write;
    bool own; // the trap flag is ours, not that of traps.cpp
} g_access;
uint32_t g_open[16];
uint32_t g_opened = 0;

Order::Entry g_log[kMostEntries];
uint32_t g_count = 0;
bool g_cut = false;
std::vector<uint64_t> g_rips;
std::vector<uint32_t> g_numbers;
std::vector<Order::Instruction> g_instructions;
size_t g_taken = 0;

bool InGuest(const void* address) { return InGuest(reinterpret_cast<uint64_t>(address)); }

void SetOpen(uint32_t page, bool open) {
#if defined(_WIN32)
    const DWORD protection = open ? PAGE_READWRITE : PAGE_NOACCESS;
    DWORD old;
    bool ok = VirtualProtect(Host(page), kPageBytes, protection, &old);
    if (uint8_t* const alias = Alias(page)) ok = VirtualProtect(alias, kPageBytes, protection, &old) && ok;
#else
    const int protection = open ? PROT_READ | PROT_WRITE : PROT_NONE;
    bool ok = mprotect(Host(page), kPageBytes, protection) == 0;
    if (uint8_t* const alias = Alias(page)) ok = mprotect(alias, kPageBytes, protection) == 0 && ok;
#endif
    if (!ok) Fail("cannot close a guest page");
}
void SetAllOpen(bool open) {
    for (const uint32_t page : g_touched) SetOpen(page, open);
}

// our own look at memory in the middle of a run. what it touches first is closed afterwards too
struct Opened {
    const bool closed = g_watching && !g_ours;
    Opened() {
        if (!closed) return;
        g_ours = true;
        SetAllOpen(true);
    }
    ~Opened() {
        if (!closed) return;
        SetAllOpen(false);
        g_ours = false;
    }
};

// false: memory isn't the reason of this fault, or there were too many pages. traps.cpp knows what to do
bool Open(uint64_t address) {
    if (!InGuest(address)) return false;
    const uint32_t page = PageOf(address);
    for (uint32_t i = 0; i < g_opened; ++i)
        if (g_open[i] == page) return false;
    if (g_present[page]) {
        SetOpen(page, true);
    } else {
        g_ours = true;
        const bool filled = Touch(address) == Fault::Filled;
        g_ours = false;
        if (!filled) return false;
    }
    if (g_opened == std::size(g_open)) Fail("one access to too many pages");
    g_open[g_opened++] = page;
    return true;
}

// adds an access whose pages are still open and closes them
void Add(uint64_t host, uint32_t what, uint32_t flags, uint32_t room) {
    Order::Entry& entry = g_log[g_count++];
    entry = {static_cast<uint32_t>(host - kBase), what, g_trial.events + g_trial.stores, flags, {}};
    if (flags & Order::kWrite)
        __real_memcpy(entry.data, reinterpret_cast<const void*>(host), std::min<size_t>(room, sizeof(entry.data)));
}
void Close() {
    for (uint32_t i = 0; i < g_opened; ++i) SetOpen(g_open[i], false);
    g_opened = 0;
    // a copy adds two
    if (g_count + 2 <= kMostEntries) return;
    // the rest runs as in the function test
    g_cut = true;
    g_watching = false;
    SetAllOpen(true);
}

uint32_t Number(uint64_t rip) {
    for (uint64_t slot = Random(rip, 0x434F4445) % kSlots;; slot = (slot + 1) % kSlots) {
        if (g_rips[slot] == rip) return g_numbers[slot];
        if (g_rips[slot] != 0) continue;
        if (g_instructions.size() == kSlots / 2) Fail("too many instructions");
        g_rips[slot] = rip;
        g_numbers[slot] = static_cast<uint32_t>(g_instructions.size());
        Order::Instruction& instruction = g_instructions.emplace_back();
        __real_memcpy(instruction.bytes, reinterpret_cast<const void*>(rip), 15);
        return g_numbers[slot];
    }
}

bool OnFault(uint64_t rip, uint64_t address, bool write, uint64_t& flags) {
    if (!g_watching || g_ours || !Open(address)) return false;
    if (g_copying) return true;
    if (g_access.rip != 0) {
        // the other page of the same access
        if (g_access.rip != rip) Fail("an access never ended");
        g_access.address = std::min(g_access.address, address);
        return true;
    }
    g_access = {rip, address, Number(rip), write, (flags & kTrapFlag) == 0};
    flags |= kTrapFlag;
    return true;
}

// true: the step was only for us
bool OnStep(uint64_t& flags) {
    if (g_access.rip == 0) return false;
    const uint32_t rest = kPageBytes - static_cast<uint32_t>(g_access.address % kPageBytes);
    Add(g_access.address, g_access.instruction, g_access.write ? Order::kWrite : 0, g_opened > 1 ? kPageBytes : rest);
    g_access.rip = 0;
    Close();
    if (!g_access.own) return false;
    flags &= ~kTrapFlag;
    return true;
}

// one call of a copy or fill function
template <typename Work>
void* Whole(void* to, const void* from, size_t size, uint32_t flags, Work work) {
    const bool reads = InGuest(from), writes = InGuest(to);
    if (!g_watching || g_ours || size == 0 || (!reads && !writes)) return work();
    g_copying = true;
    void* const result = work();
    g_copying = false;
    const uint32_t bytes = static_cast<uint32_t>(size);
    if (reads) Add(reinterpret_cast<uint64_t>(from), bytes, flags | Order::kSized, 0);
    if (writes) Add(reinterpret_cast<uint64_t>(to), bytes, flags | Order::kSized | Order::kWrite, bytes);
    Close();
    return result;
}

#if defined(_WIN32)
DWORD g_thread;

LONG CALLBACK OnException(EXCEPTION_POINTERS* info) {
    const EXCEPTION_RECORD& record = *info->ExceptionRecord;
    const bool fault = record.ExceptionCode == EXCEPTION_ACCESS_VIOLATION;
    if ((!fault && record.ExceptionCode != EXCEPTION_SINGLE_STEP) || GetCurrentThreadId() != g_thread)
        return EXCEPTION_CONTINUE_SEARCH;
    const Traps::Busy busy;
    CONTEXT& context = *info->ContextRecord;
    uint64_t flags = context.EFlags;
    const bool done = fault ? OnFault(context.Rip, record.ExceptionInformation[1], record.ExceptionInformation[0] == 1, flags)
                            : OnStep(flags);
    context.EFlags = static_cast<DWORD>(flags);
    return done ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}

void InstallHandlers() {
    g_thread = GetCurrentThreadId();
    if (!AddVectoredExceptionHandler(1, OnException)) Fail("cannot watch guest memory");
}
#else
struct sigaction g_faults, g_buses, g_steps; // of traps.cpp

void OnSignal(int signal, siginfo_t* info, void* raw) {
    auto& reg = static_cast<ucontext_t*>(raw)->uc_mcontext.gregs;
    bool done = false;
    {
        const Traps::Busy busy;
        uint64_t flags = static_cast<uint64_t>(reg[REG_EFL]);
        if (signal != SIGTRAP)
            done = OnFault(static_cast<uint64_t>(reg[REG_RIP]), reinterpret_cast<uint64_t>(info->si_addr),
                           (reg[REG_ERR] & 2) != 0, flags);
        else if (info->si_code == TRAP_TRACE)
            done = OnStep(flags);
        reg[REG_EFL] = static_cast<greg_t>(flags);
    }
    if (!done) (signal == SIGTRAP ? g_steps : signal == SIGBUS ? g_buses : g_faults).sa_sigaction(signal, info, raw);
}

void InstallHandlers() {
    struct sigaction action{};
    action.sa_sigaction = OnSignal;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&action.sa_mask);
    sigaddset(&action.sa_mask, SIGUSR1); // the time limit
    if (sigaction(SIGSEGV, &action, &g_faults) != 0 || sigaction(SIGBUS, &action, &g_buses) != 0 ||
        sigaction(SIGTRAP, &action, &g_steps) != 0)
        Fail("cannot watch guest memory");
}
#endif
} // namespace

void Write(uint32_t address, uint32_t value) {
    const Opened opened;
    WriteToOpen(address, value);
}

uint64_t Changes() {
    const Opened opened;
    return ChangesOfOpen();
}
} // namespace Memory

namespace Order {
using namespace Memory;

void Install() {
    g_rips.assign(kSlots, 0);
    g_numbers.assign(kSlots, 0);
    g_instructions.reserve(kSlots / 2); // the handler must not allocate
    InstallHandlers();
    g_installed = true;
}

void Start() {
    g_count = 0;
    g_cut = false;
    if (!g_installed) return;
    SetAllOpen(false);
    g_watching = true;
}

// a run can end in the middle of an access
void Stop() {
    if (g_watching) SetAllOpen(true);
    g_watching = g_ours = g_copying = false;
    g_access.rip = 0;
    g_opened = 0;
}

Log Take() {
    const Log log{g_log, g_count, g_cut, g_instructions.data() + g_taken, static_cast<uint32_t>(g_instructions.size() - g_taken)};
    g_taken = g_instructions.size();
    return log;
}
} // namespace Order
} // namespace Exam

extern "C" {
void* __wrap_memcpy(void* to, const void* from, size_t size) {
    return Exam::Memory::Whole(to, from, size, Exam::Order::kWhole, [&] { return __real_memcpy(to, from, size); });
}
void* __wrap_memmove(void* to, const void* from, size_t size) {
    return Exam::Memory::Whole(to, from, size, Exam::Order::kWhole, [&] { return __real_memmove(to, from, size); });
}
void* __wrap_memset(void* to, int value, size_t size) {
    return Exam::Memory::Whole(to, nullptr, size, Exam::Order::kWhole, [&] { return __real_memset(to, value, size); });
}
// order_stated.h
void* exam_copy(void* to, const void* from, size_t size) {
    return Exam::Memory::Whole(to, from, size, 0, [&] { return __real_memcpy(to, from, size); });
}
void* exam_move(void* to, const void* from, size_t size) { return __wrap_memmove(to, from, size); }
void* exam_set(void* to, int value, size_t size) { return __wrap_memset(to, value, size); }
}
