// counts the calls of an instrumented game. only the exam links this, into clang's and into fastgen's program,
// with --wrap for the symbols below. the counts are in a mapped file, so they survive every way to exit.
#include "guest_abi/guest_abi.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

#ifdef MKW_TRANSLATED_CODE
#error "the natives belong to the game this is linked with"
#endif

namespace {
// the same numbers as in instrument.py and counts.py
enum Kind : uint32_t { kFunction = 1, kCalled, kResident, kTaken, kDeclined, kPending, kNative };

constexpr uint32_t kHook = 0xFE; // no graphics command
constexpr uint32_t kSlotBits = 22, kNames = 8192, kFirstKnown = 4096;

struct Slot {
    std::atomic<uint64_t> key; // kind, call site, value. 0 = free
    std::atomic<uint64_t> count;
};
struct Name {
    uint32_t address;
    char text[124];
};
struct File {
    char magic[8];
    uint32_t slotBits, names;
    std::atomic<uint64_t> lost;
    char reserved[40];
    Name name[kNames];
    Slot slot[size_t{1} << kSlotBits];
};
static_assert(sizeof(Slot) == 16 && sizeof(Name) == 128 && offsetof(File, name) == 64);

[[noreturn]] void Stop(const char* why) {
    std::fprintf(stderr, "call counter: %s\n", why);
    std::fflush(stderr);
    std::_Exit(97);
}

// a new file is zero, and the system writes it back even when the program is killed
File* Open() {
    const char* path = std::getenv("EXAM_CALL_COUNTS");
    if (!path) Stop("EXAM_CALL_COUNTS is not set");
#ifdef _WIN32
    const HANDLE file = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) Stop("cannot create the file");
    const HANDLE mapping = CreateFileMappingA(file, nullptr, PAGE_READWRITE, 0, sizeof(File), nullptr);
    void* memory = mapping ? MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(File)) : nullptr;
    if (!memory) Stop("cannot map the file");
#else
    const int file = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (file < 0 || ftruncate(file, sizeof(File)) != 0) Stop("cannot create the file");
    void* memory = mmap(nullptr, sizeof(File), PROT_READ | PROT_WRITE, MAP_SHARED, file, 0);
    if (memory == MAP_FAILED) Stop("cannot map the file");
    close(file);
#endif
    File* counts = static_cast<File*>(memory);
    std::memcpy(counts->magic, "WCCALLS1", 8);
    counts->slotBits = kSlotBits;
    counts->names = kNames;
    return counts;
}
File& Counts() {
    static File* const counts = Open();
    return *counts;
}

void Add(Kind kind, uint32_t site, uint32_t value) {
    File& counts = Counts();
    const uint64_t key = uint64_t{kind} << 60 | uint64_t{site} << 32 | value;
    constexpr size_t kMask = (size_t{1} << kSlotBits) - 1;
    size_t index = key * 0x9E3779B97F4A7C15ull >> (64 - kSlotBits);
    for (size_t tries = 0; tries <= kMask; ++tries, index = (index + 1) & kMask) {
        Slot& slot = counts.slot[index];
        uint64_t held = slot.key.load(std::memory_order_relaxed);
        if (held == 0 && slot.key.compare_exchange_strong(held, key, std::memory_order_relaxed)) held = key;
        if (held == key) {
            slot.count.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    counts.lost.fetch_add(1, std::memory_order_relaxed);
}

// the call that has not arrived anywhere yet. what starts next is what it reached.
thread_local uint32_t g_site = 0;

void SetName(uint32_t number, uint32_t address, const char* text) {
    Name& name = Counts().name[number];
    name.address = address;
    if (std::strlen(text) >= sizeof(name.text)) Stop("a name is too long");
    std::strcpy(name.text, text);
}
void Started(uint32_t native) {
    Add(kNative, std::exchange(g_site, 0), native);
}

// natives the registry hands out
void (*g_registered[kFirstKnown])(CpuContext*);
uint32_t g_registeredCount = 0;

template <size_t Index> void Registered(CpuContext* cpu) {
    Started(Index);
    g_registered[Index](cpu);
}
template <size_t... Index> constexpr auto AllRegistered(std::index_sequence<Index...>) {
    return std::array<void (*)(CpuContext*), sizeof...(Index)>{&Registered<Index>...};
}
constexpr auto kRegistered = AllRegistered(std::make_index_sequence<kFirstKnown>{});

// host functions translated code calls by name
template <class Function> struct Known;
template <class Result, class... Arguments> struct Known<Result(Arguments...)> {
    template <Result (*Real)(Arguments...), uint32_t Number> static Result Start(Arguments... arguments) {
        Started(kFirstKnown + Number);
        return Real(arguments...);
    }
};
} // namespace

// a stand-in for a translated function, as everything outside its own file calls it
using Entry = void(CpuContext*);
static Entry* Counted(Entry* entry);

extern "C" {
void __real_GX_HLE_FIFO_WriteCommand(uint8_t command, uint32_t first, uint32_t second);
void __wrap_GX_HLE_FIFO_WriteCommand(uint8_t command, uint32_t first, uint32_t second) {
    if (command != kHook) {
        __real_GX_HLE_FIFO_WriteCommand(command, first, second);
        return;
    }
    const Kind kind = static_cast<Kind>(first >> 28);
    const uint32_t number = first & 0x0FFFFFFFu;
    switch (kind) {
    case kFunction:
        Add(kind, std::exchange(g_site, 0), number << 1 | (second != 0));
        break;
    case kCalled:
    case kResident:
        g_site = number;
        Add(kind, number, second);
        if (GuestCallbacks::InterruptServiceDue()) Add(kPending, number, 0);
        break;
    case kTaken:
        g_site = second ? number : 0;
        Add(kind, number, 0);
        break;
    case kDeclined:
        g_site = 0;
        Add(kind, number, 0);
        break;
    default:
        Stop("unknown hook");
    }
}

// TranslatedFunctionRegistry::RegisterSymbol(TranslatedFunctionInfo), which every host function goes through
void __real__ZN26TranslatedFunctionRegistry14RegisterSymbolE22TranslatedFunctionInfo(TranslatedFunctionInfo info);
void __wrap__ZN26TranslatedFunctionRegistry14RegisterSymbolE22TranslatedFunctionInfo(TranslatedFunctionInfo info) {
    if (info.kind == FunctionKind::Native && info.rawCpuInvoker) {
        if (g_registeredCount == kFirstKnown) Stop("too many natives");
        const uint32_t number = g_registeredCount++;
        SetName(number, info.address, info.name);
        g_registered[number] = std::exchange(info.rawCpuInvoker, kRegistered[number]);
    } else if (info.rawCpuInvoker) {
        // the dispatch tables name a stand-in themselves, so it keeps the address they have
        info.rawCpuInvoker = Counted(info.rawCpuInvoker);
    }
    __real__ZN26TranslatedFunctionRegistry14RegisterSymbolE22TranslatedFunctionInfo(info);
}
}

// a jump keeps every argument where it is, whatever the function takes
#define KNOWN_NATIVE(number, function)                                                                     \
    extern "C" decltype(function) __real_##function;                                                       \
    extern "C" {                                                                                           \
    decltype(&function) counted_##function = &Known<decltype(function)>::Start<&__real_##function, number>; \
    }                                                                                                      \
    asm(".text\n.globl __wrap_" #function "\n__wrap_" #function ": jmp *counted_" #function "(%rip)\n");
#include "known_natives.inc"

#define STAND_IN(number, function)                  \
    extern "C" void function(CpuContext*);          \
    extern "C" void __wrap_##function(CpuContext*); \
    KNOWN_NATIVE(number, function)
#include "stand_ins.inc"
#undef STAND_IN

static Entry* Counted(Entry* entry) {
#define STAND_IN(number, function) \
    if (entry == &__real_##function || entry == &__wrap_##function) return &__wrap_##function;
#include "stand_ins.inc"
#undef STAND_IN
    Stop("a stand-in that is not in stand_ins.inc");
}
