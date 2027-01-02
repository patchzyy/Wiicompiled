// every function of the game starts with a breakpoint. the function under test passes its own once,
// any other hit is a call it made: it is recorded, answered from the seed and returns to the caller.
// the places that prove what ran have one as well. it is gone after the first hit, so the code itself stays as it is.
#include "exam.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mutex>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <csignal>
#include <pthread.h>
#include <sys/mman.h>
#include <ucontext.h>
#endif

extern "C" {
__attribute__((sysv_abi)) int exam_enter(CpuContext* context, uint64_t target, void* after);
void exam_abandon();
void exam_throw();
extern const uint64_t exam_host_pattern[28];
const uint64_t exam_host_pattern[28] = {
    0xB1B1000000000001, 0xB2B2000000000002, 0xB3B3000000000003, 0xB4B4000000000004, 0xB5B5000000000005,
    0xB6B6000000000006, 0xB7B7000000000007, 0,
    0xC600, 0xC601, 0xC700, 0xC701, 0xC800, 0xC801, 0xC900, 0xC901, 0xCA00, 0xCA01,
    0xCB00, 0xCB01, 0xCC00, 0xCC01, 0xCD00, 0xCD01, 0xCE00, 0xCE01, 0xCF00, 0xCF01};
void exam_throw_now() { Exam::Throw(); }
}

namespace Exam {

void Finish(Outcome outcome) {
    __asm__ volatile("jmp exam_abandon" : : "a"(static_cast<int>(outcome)));
    __builtin_unreachable();
}

namespace Traps {
namespace {
#if defined(_WIN32)
constexpr bool kWindows = true;
#else
constexpr bool kWindows = false;
#endif
constexpr uint8_t kBreakpoint = 0xCC;
constexpr uint64_t kTrapFlag = 0x100;
enum class Kind : uint8_t { Public, Body, Fast, Variant };

// as entry.S stores it
struct HostState {
    uint64_t general[8]; // rbx rbp rsi r12 r13 r14 r15 rdi
    uint8_t vectors[10][16];
};

struct Entry {
    uint64_t address;
    uint32_t owner;
    Kind kind;
    uint8_t byte;
    bool open = false;
    bool seen = false; // a variant, as Place::Seen
};
std::vector<Entry> g_entries;
Entry* g_stepping = nullptr;
bool g_broken = false;

// Seen: in an earlier run of the same item that finished, once is enough
enum class Place : uint8_t { Waiting, Armed, Ran, Seen };
std::vector<Place> g_places;
std::vector<uint8_t> g_placeBytes;
std::vector<const ExamPlaces*> g_watched;     // what this run can execute
std::vector<Entry*> g_entered;                // variants that lost their breakpoint in this run
std::vector<const ExamPlaces*> g_itemPlaces;  // what any run of this item could
std::vector<Entry*> g_itemEntered;            // seen ones
std::vector<uint32_t> g_ran, g_ranVariants;

struct Machine {
    uint64_t rip, rsp, flags, rax, rbx, rcx, rdx, rsi, rdi, r8, r9, r10, r11;
    uint8_t* vectors; // xmm0 to xmm15
};

std::atomic<int> g_busy{0};
std::atomic<int64_t> g_deadline{0};
std::mutex g_interrupting; // while the watchdog has it, it may have suspended the thread that runs the game
unsigned g_milliseconds = 0;

int64_t Now() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

Entry* Find(uint64_t address) {
    const auto found = std::lower_bound(g_entries.begin(), g_entries.end(), address,
                                        [](const Entry& entry, uint64_t value) { return entry.address < value; });
    return found != g_entries.end() && found->address == address ? &*found : nullptr;
}

void Patch(const Entry& entry, uint8_t byte) { *reinterpret_cast<volatile uint8_t*>(entry.address) = byte; }

uint64_t Address(const ExamPlaces& places, uint32_t index) { return places.base + (places.offsets[index] & ~kEveryRun); }

void Patch(const ExamPlaces& places, uint32_t index, uint8_t byte) {
    *reinterpret_cast<volatile uint8_t*>(Address(places, index)) = byte;
}

// called from the trap handler too, there is room for everything in the vectors
void WatchPlaces(const ExamPlaces* places) {
    if (!places || std::find(g_watched.begin(), g_watched.end(), places) != g_watched.end()) return;
    g_watched.push_back(places);
    if (std::find(g_itemPlaces.begin(), g_itemPlaces.end(), places) == g_itemPlaces.end()) g_itemPlaces.push_back(places);
    for (uint32_t i = 0; i < places->count; ++i) {
        Place& place = g_places[places->first + i];
        // the first byte of the function belongs to its entry, see EnterPlaces
        if (place != Place::Waiting || Address(*places, i) == places->base) continue;
        g_placeBytes[places->first + i] = *reinterpret_cast<const uint8_t*>(Address(*places, i));
        Patch(*places, i, kBreakpoint);
        place = Place::Armed;
    }
}

// the fast entry was passed: a place there has run
void EnterPlaces(uint64_t address) {
    for (const ExamPlaces* const places : g_watched) {
        if (places->base != address || places->count == 0 || Address(*places, 0) != address) continue;
        Place& place = g_places[places->first];
        if (place == Place::Waiting) place = Place::Ran;
    }
}

bool OnPlace(Machine& machine, uint64_t address) {
    for (const ExamPlaces* const places : g_watched) {
        const uint32_t* const end = places->offsets + places->count;
        if (address < places->base) continue;
        const uint32_t* const found = std::lower_bound(places->offsets, end, address - places->base, [](uint32_t offset, uint64_t value) {
            return (offset & ~kEveryRun) < value;
        });
        const uint32_t index = static_cast<uint32_t>(found - places->offsets), number = places->first + index;
        if (found == end || Address(*places, index) != address) continue;
        if (g_places[number] != Place::Armed) return false;
        Patch(*places, index, g_placeBytes[number]);
        g_places[number] = Place::Ran;
        machine.rip = address;
        return true;
    }
    return false;
}

// no breakpoint of a place is left in the code after this
void CollectPlaces(bool finished) {
    g_ran.clear();
    for (const ExamPlaces* const places : g_watched) {
        for (uint32_t i = 0; i < places->count; ++i) {
            const uint32_t number = places->first + i;
            Place& place = g_places[number];
            if (place == Place::Armed) {
                Patch(*places, i, g_placeBytes[number]);
                place = Place::Waiting;
            } else if (place == Place::Ran) {
                g_ran.push_back(number);
                place = finished && !(places->offsets[i] & kEveryRun) ? Place::Seen : Place::Waiting;
            }
        }
    }
    g_watched.clear();
    g_ranVariants.clear();
    for (Entry* const entry : g_entered) {
        Patch(*entry, kBreakpoint);
        if (entry->seen) continue;
        g_ranVariants.push_back(entry->owner);
        if (!finished) continue;
        entry->seen = true;
        g_itemEntered.push_back(entry);
    }
    g_entered.clear();
}

bool InGame(uint64_t rip) { return rip >= g_entries.front().address && rip < g_entries.back().address; }

void Abandon(Machine& machine, Outcome outcome) {
    machine.rip = reinterpret_cast<uint64_t>(&exam_abandon);
    machine.rax = static_cast<uint64_t>(outcome);
    machine.flags &= ~kTrapFlag;
}

// nothing a caller isn't promised survives a call
void Poison(Machine& machine, bool win64) {
    const uint64_t junk = 0xDEAD000000000000ull | g_trial.events;
    machine.rax = machine.rcx = machine.rdx = machine.r8 = machine.r9 = machine.r10 = machine.r11 = junk;
    if (!win64) machine.rsi = machine.rdi = junk;
    std::memset(machine.vectors, 0xFD, (win64 ? 6 : 16) * 16);
    machine.flags |= 0x8D5; // all arithmetic flags
}

bool OnBreakpoint(Machine& machine, uint64_t address) {
    Entry* const entry = Find(address);
    if (!entry) return OnPlace(machine, address);
    if (entry->kind == Kind::Variant) {
        // once in every run is enough to know that it ran
        Patch(*entry, entry->byte);
        g_entered.push_back(entry);
        WatchPlaces(exam_variants[entry->owner]);
        EnterPlaces(address);
        machine.rip = address;
        return true;
    }
    if (entry->open) {
        entry->open = false;
        Patch(*entry, entry->byte);
        EnterPlaces(address);
        g_stepping = entry;
        machine.rip = address;
        machine.flags |= kTrapFlag;
        return true;
    }

    const bool win64 = kWindows && entry->kind == Kind::Public;
    auto* const context = reinterpret_cast<CpuContext*>(entry->kind == Kind::Fast ? machine.rbx - 128
                                                        : win64                   ? machine.rcx
                                                                                  : machine.rdi);
    const After after = Record(Event::Body, exam_functions[entry->owner].nameHash, nullptr, 0, context);
    if (after == After::Stop) {
        Abandon(machine, g_trial.outcome);
        return true;
    }
    Answer(context);
    Poison(machine, win64);
    if (after == After::Throw) {
        machine.rip = reinterpret_cast<uint64_t>(&exam_throw);
        return true;
    }
    std::memcpy(&machine.rip, reinterpret_cast<const void*>(machine.rsp), 8);
    machine.rsp += 8;
    return true;
}

bool OnStep(Machine& machine) {
    if (!g_stepping) return false;
    Patch(*g_stepping, kBreakpoint);
    g_stepping = nullptr;
    machine.flags &= ~kTrapFlag;
    return true;
}

bool OnFault(Machine& machine, uint64_t address) {
    switch (Memory::Touch(address)) {
    case Memory::Fault::Filled: return true;
    case Memory::Fault::TooMany:
        // in the middle of our own code there is nothing to come back to
        if (g_busy.load() > 1) return false;
        Abandon(machine, Outcome::Pages);
        return true;
    case Memory::Fault::Outside: break;
    }
    return false;
}

bool OnCrash(Machine& machine, const char* what, uint64_t address) {
    if (g_deadline.load() == 0 || g_busy.load() > 1) return false;
    std::fprintf(stderr, "exam: %s at %llx, address %llx\n", what, static_cast<unsigned long long>(machine.rip),
                 static_cast<unsigned long long>(address));
    g_broken = true;
    Abandon(machine, Outcome::Crash);
    return true;
}

#if defined(_WIN32)
HANDLE g_thread;
DWORD g_threadId;

LONG CALLBACK OnException(EXCEPTION_POINTERS* info) {
    if (GetCurrentThreadId() != g_threadId) return EXCEPTION_CONTINUE_SEARCH;
    const EXCEPTION_RECORD& record = *info->ExceptionRecord;
    CONTEXT& from = *info->ContextRecord;
    const DWORD code = record.ExceptionCode;
    const bool crash = code == EXCEPTION_ILLEGAL_INSTRUCTION || code == EXCEPTION_PRIV_INSTRUCTION ||
                       code == EXCEPTION_INT_DIVIDE_BY_ZERO || code == EXCEPTION_INT_OVERFLOW ||
                       code == EXCEPTION_DATATYPE_MISALIGNMENT;
    if (code != EXCEPTION_BREAKPOINT && code != EXCEPTION_SINGLE_STEP && code != EXCEPTION_ACCESS_VIOLATION && !crash)
        return EXCEPTION_CONTINUE_SEARCH;

    const Busy busy;
    const PlainFloat plain;
    Machine machine{from.Rip, from.Rsp, from.EFlags, from.Rax, from.Rbx, from.Rcx, from.Rdx, from.Rsi, from.Rdi,
                    from.R8, from.R9, from.R10, from.R11, reinterpret_cast<uint8_t*>(&from.Xmm0)};
    const uint64_t at = reinterpret_cast<uint64_t>(record.ExceptionAddress);
    bool handled = false;
    uint64_t address = 0;
    if (code == EXCEPTION_BREAKPOINT) {
        handled = OnBreakpoint(machine, at);
    } else if (code == EXCEPTION_SINGLE_STEP) {
        handled = OnStep(machine);
    } else if (code == EXCEPTION_ACCESS_VIOLATION) {
        address = record.ExceptionInformation[1];
        handled = OnFault(machine, address);
    }
    if (!handled && !OnCrash(machine, "crash", address)) return EXCEPTION_CONTINUE_SEARCH;
    from.Rip = machine.rip, from.Rsp = machine.rsp, from.EFlags = static_cast<DWORD>(machine.flags);
    from.Rax = machine.rax, from.Rcx = machine.rcx, from.Rdx = machine.rdx, from.Rsi = machine.rsi;
    from.Rdi = machine.rdi, from.R8 = machine.r8, from.R9 = machine.r9, from.R10 = machine.r10, from.R11 = machine.r11;
    return EXCEPTION_CONTINUE_EXECUTION;
}

void MakeWritable(uint64_t first, uint64_t last) {
    DWORD old;
    if (!VirtualProtect(reinterpret_cast<void*>(first), last - first + 1, PAGE_EXECUTE_READWRITE, &old)) {
        std::fprintf(stderr, "exam: cannot write to the game's code\n");
        std::_Exit(4);
    }
}

void InstallHandlers() {
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_thread, 0, FALSE,
                         DUPLICATE_SAME_ACCESS) ||
        !AddVectoredExceptionHandler(1, OnException))
        std::_Exit(4);
    g_threadId = GetCurrentThreadId();
}

// false: not at a place where it can be stopped, try again
void Interrupt() {
    if (SuspendThread(g_thread) == static_cast<DWORD>(-1)) return;
    CONTEXT context{};
    context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    if (GetThreadContext(g_thread, &context) && g_deadline.load() != 0 && g_busy.load() == 0 && InGame(context.Rip)) {
        context.Rip = reinterpret_cast<uint64_t>(&exam_abandon);
        context.Rax = static_cast<uint64_t>(Outcome::Timeout);
        context.EFlags &= ~static_cast<DWORD>(kTrapFlag);
        if (SetThreadContext(g_thread, &context)) g_deadline = 0;
    }
    ResumeThread(g_thread);
}
#else
pthread_t g_thread;

void OnSignal(int signal, siginfo_t* info, void* raw) {
    auto& from = static_cast<ucontext_t*>(raw)->uc_mcontext;
    auto& reg = from.gregs;
    const auto get = [&](int index) { return static_cast<uint64_t>(reg[index]); };
    Machine machine{get(REG_RIP), get(REG_RSP), get(REG_EFL), get(REG_RAX), get(REG_RBX), get(REG_RCX), get(REG_RDX),
                    get(REG_RSI), get(REG_RDI), get(REG_R8), get(REG_R9), get(REG_R10), get(REG_R11),
                    reinterpret_cast<uint8_t*>(from.fpregs->_xmm)};
    bool handled = false;
    uint64_t address = 0;
    if (signal == SIGUSR1) {
        // the time limit. not at a place where it can be stopped: the watchdog asks again
        // it can also come late, then the limit is already another run's
        const int64_t deadline = g_deadline.load();
        if (deadline == 0 || Now() <= deadline || g_busy.load() != 0 || !InGame(machine.rip)) return;
        g_deadline = 0;
        Abandon(machine, Outcome::Timeout);
        handled = true;
    } else {
        const Busy busy;
        const PlainFloat plain;
        if (signal == SIGTRAP) {
            handled = info->si_code == TRAP_TRACE ? OnStep(machine) : OnBreakpoint(machine, machine.rip - 1);
        } else if (signal == SIGSEGV || signal == SIGBUS) {
            address = reinterpret_cast<uint64_t>(info->si_addr);
            handled = OnFault(machine, address);
        }
        if (!handled) handled = OnCrash(machine, "crash", address);
    }
    if (!handled) {
        std::signal(signal, SIG_DFL); // happens again when we return, and ends the process
        return;
    }
    const auto put = [&](int index, uint64_t value) { reg[index] = static_cast<greg_t>(value); };
    put(REG_RIP, machine.rip), put(REG_RSP, machine.rsp), put(REG_EFL, machine.flags), put(REG_RAX, machine.rax);
    put(REG_RCX, machine.rcx), put(REG_RDX, machine.rdx), put(REG_RSI, machine.rsi), put(REG_RDI, machine.rdi);
    put(REG_R8, machine.r8), put(REG_R9, machine.r9), put(REG_R10, machine.r10), put(REG_R11, machine.r11);
}

void MakeWritable(uint64_t first, uint64_t last) {
    first &= ~uint64_t{4095};
    if (mprotect(reinterpret_cast<void*>(first), last - first + 1, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        std::fprintf(stderr, "exam: cannot write to the game's code\n");
        std::_Exit(4);
    }
}

void InstallHandlers() {
    static uint8_t stack[256 * 1024];
    const stack_t alternate{stack, 0, sizeof(stack)};
    struct sigaction action{};
    action.sa_sigaction = OnSignal;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&action.sa_mask);
    sigaddset(&action.sa_mask, SIGUSR1);
    bool ok = sigaltstack(&alternate, nullptr) == 0;
    for (const int signal : {SIGTRAP, SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGUSR1})
        ok = sigaction(signal, &action, nullptr) == 0 && ok;
    if (!ok) std::_Exit(4);
    g_thread = pthread_self();
}

void Interrupt() { pthread_kill(g_thread, SIGUSR1); }
#endif

// what earlier runs left on the stack could be just what code that reads too much expects
__attribute__((noinline)) void SoilStack() {
    uint8_t junk[64 * 1024];
    std::memset(junk, 0xDB, sizeof(junk));
    __asm__ volatile("" : : "r"(junk) : "memory");
}

// the public entry, the body and fastgen's entry of a function, as far as they are separate
template <typename Each>
void EachEntry(uint32_t index, Each each) {
    const ExamFunction& function = exam_functions[index];
    if (function.publicEntry) each(function.publicEntry, Kind::Public);
    if (function.body) each(function.body, Kind::Body);
    if (function.fast) each(function.fast, Kind::Fast);
}
} // namespace

Busy::Busy() { g_busy.fetch_add(1); }
Busy::~Busy() { g_busy.fetch_sub(1); }
bool Broken() { return g_broken; }
const std::vector<uint32_t>& Places() { return g_ran; }
const std::vector<uint32_t>& Variants() { return g_ranVariants; }
void NewItem() {
    for (const ExamPlaces* const places : g_itemPlaces)
        std::fill_n(g_places.begin() + places->first, places->count, Place::Waiting);
    g_itemPlaces.clear();
    for (Entry* const entry : g_itemEntered) entry->seen = false;
    g_itemEntered.clear();
}

void Install() {
    for (uint32_t i = 0; i < exam_function_count; ++i) {
        EachEntry(i, [&](uint64_t address, Kind kind) {
            g_entries.push_back({address, static_cast<uint32_t>(exam_functions[i].owner), kind, 0});
        });
    }
    // the handler must not allocate
    g_entered.reserve(exam_variant_count);
    g_watched.reserve(exam_variant_count + 1);
    g_itemPlaces.reserve(exam_variant_count + 1);
    g_places.assign(exam_place_count, Place::Waiting);
    g_placeBytes.assign(exam_place_count, 0);
    for (uint32_t i = 0; i < exam_variant_count; ++i) g_entries.push_back({exam_variants[i]->base, i, Kind::Variant, 0});
    // where names share an address, the last kind in the enum is how translated code calls it
    std::sort(g_entries.begin(), g_entries.end(), [](const Entry& a, const Entry& b) {
        return a.address != b.address ? a.address < b.address : a.kind > b.kind;
    });
    for (size_t i = 1; i < g_entries.size(); ++i) {
        if (g_entries[i].address == g_entries[i - 1].address && g_entries[i].owner != g_entries[i - 1].owner) {
            std::fprintf(stderr, "exam: two functions share one address, don't merge identical code\n");
            std::_Exit(4);
        }
    }
    g_entries.erase(std::unique(g_entries.begin(), g_entries.end(),
                                [](const Entry& a, const Entry& b) { return a.address == b.address; }),
                    g_entries.end());
    if (g_entries.empty()) {
        std::fprintf(stderr, "exam: no functions\n");
        std::_Exit(4);
    }
    uint64_t last = g_entries.back().address;
    const auto reach = [&](const ExamPlaces* places) {
        if (places && places->count) last = std::max(last, Address(*places, places->count - 1));
    };
    for (uint32_t i = 0; i < exam_function_count; ++i) reach(exam_functions[i].places);
    for (uint32_t i = 0; i < exam_variant_count; ++i) reach(exam_variants[i]);
    MakeWritable(g_entries.front().address, last);
    for (Entry& entry : g_entries) {
        entry.byte = *reinterpret_cast<const uint8_t*>(entry.address);
        Patch(entry, kBreakpoint);
    }
    InstallHandlers();
}

void Watch(unsigned milliseconds) {
    g_milliseconds = milliseconds;
    std::thread([] {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            const std::lock_guard lock(g_interrupting);
            const int64_t deadline = g_deadline.load();
            if (deadline != 0 && Now() > deadline) Interrupt();
        }
    }).detach();
}

// a process that ends while its thread is suspended loses the watchdog first, and then nobody resumes it
void Unwatch() {
    const std::lock_guard lock(g_interrupting);
    g_deadline = 0;
}

Outcome Run(uint32_t function, uint64_t address, bool win64, CpuContext* context) {
    if (g_stepping) {
        Patch(*g_stepping, kBreakpoint);
        g_stepping = nullptr;
    }
    std::vector<Entry*> opened;
    const auto open = [&](uint32_t index) {
        EachEntry(index, [&](uint64_t at, Kind kind) {
            // nothing but another call reaches the fast entry of a resumable function
            if (kind == Kind::Fast && exam_functions[index].resumable) return;
            Entry* const entry = Find(at);
            entry->open = true;
            opened.push_back(entry);
        });
    };
    if (function != kNoFunction) {
        open(function);
        if (exam_functions[function].owner != function) open(static_cast<uint32_t>(exam_functions[function].owner));
        WatchPlaces(exam_functions[function].places);
    }

    HostState after{};
    Outcome outcome;
    SoilStack();
    g_busy = 0;
    g_deadline = Now() + int64_t{g_milliseconds} * 1000;
    try {
        outcome = static_cast<Outcome>(exam_enter(context, address, &after));
    } catch (const Stop&) {
        outcome = Outcome::Unwound;
    } catch (const GuestJump&) {
        outcome = Outcome::Jumped;
    } catch (const std::exception&) {
        outcome = Outcome::Trapped;
    }
    Unwatch();
    g_busy = 0;
    for (Entry* const entry : opened) entry->open = false;
    CollectPlaces(outcome <= Outcome::Trapped);

    if (outcome == Outcome::Returned) {
        const auto& pattern = exam_host_pattern;
        bool kept = true;
        for (const int i : {0, 1, 3, 4, 5, 6}) kept &= after.general[i] == pattern[i];
        if (win64) {
            kept &= after.general[2] == pattern[2] && after.general[7] == reinterpret_cast<uint64_t>(context);
            kept &= std::memcmp(after.vectors, pattern + 8, sizeof(after.vectors)) == 0;
        }
        if (!kept) outcome = Outcome::HostState;
    }
    return outcome;
}

} // namespace Traps
} // namespace Exam
