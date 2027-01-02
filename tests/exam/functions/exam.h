#pragma once
// shared by everything in a function test image. one image holds one generator's version of a game.
#include "guest_abi/guest_abi.h"

#include <cstddef>
#include <cstdint>
#include <vector>

// written by hints.py
struct ExamHints {
    uint32_t quantized; // a bit for every quantization register the function tests
    uint32_t wordCount;
    uint32_t data[];    // for each of eight rounds the value of those registers, then the words
};
// written by places.py: code whose first byte proves that an operation ran. only fastgen's version has any
struct ExamPlaces {
    uint64_t base; // fast entry
    uint32_t first, count;
    uint32_t offsets[]; // rising. kEveryRun: whether it ran matters in each run, not only once
};
inline constexpr uint32_t kEveryRun = 1u << 31;
// written by image.py: every function with its entry points, 0 where the generator has none
struct ExamFunction {
    uint64_t nameHash;
    uint64_t address;     // guest address, 0 when the name doesn't have one
    uint64_t publicEntry; // what host code calls
    uint64_t body;        // what translated code and tables call
    uint64_t fast;        // fastgen's own convention
    uint64_t owner;       // index of the function an alias stands for, otherwise its own index
    uint64_t resumable;   // calls setjmp: its body doesn't go through fast
    const ExamHints* hints;
    const ExamPlaces* places;
};
struct ExamNative {
    const char* name;
    void (*entry)(CpuContext*);
};
extern "C" const ExamFunction exam_functions[];
extern "C" const uint64_t exam_function_count;
// fastgen's entries of the bodies that don't take a context. only noticed, clang has nothing like them
extern "C" const ExamPlaces* const exam_variants[];
extern "C" const uint64_t exam_variant_count;
extern "C" const uint64_t exam_place_count;
extern const ExamNative g_examNatives[];
extern const size_t g_examNativeCount;

namespace Exam {

enum class Event : uint8_t { Body, Registry, Native, Store, Fifo, Service, Mark, Jump, Option, Fatal, Count };

// finished outcomes come first, the rest says why a run can't be compared
enum class Outcome : uint8_t { Returned, Unwound, Jumped, Trapped, Limit, Fatal, Timeout, Pages, Crash, HostState };

struct Digest {
    uint64_t value = 0x6A09E667F3BCC908ull;
    void Add(uint64_t word) {
        value = (value ^ word) * 0x9E3779B97F4A7C15ull;
        value ^= value >> 32;
    }
    void Add(const void* data, size_t size);
};

// one stream per purpose, so one generator reading more of it can't shift the others
uint64_t Random(uint64_t seed, uint64_t a, uint64_t b = 0);
uint32_t GuestWord(uint64_t random, unsigned profile);
uint32_t FunctionAddress(uint64_t random); // of something that can be called
uint32_t NativeAddress(uint64_t random);   // of a function the runtime replaces, 0 without one
uint64_t GuestDouble(uint64_t random);
constexpr uint64_t NameHash(const char* name) {
    uint64_t hash = 0xCBF29CE484222325ull;
    while (*name) hash = (hash ^ static_cast<uint8_t>(*name++)) * 0x100000001B3ull;
    return hash;
}

struct Trial {
    uint64_t seed = 0;
    unsigned profile = 0;
    uint32_t function = 0;
    bool published = false; // registry lookups are final, as in a running game
    bool strange = false;   // functions may be missing and return addresses may be nonsense
    bool unwindAtLimit = false;
    const uint32_t* words = nullptr; // constants the function compares something with
    uint32_t wordCount = 0;
    uint32_t throwAt = ~0u; // this recorded call throws instead of returning
    uint32_t events = 0;
    uint32_t stores = 0;
    Outcome outcome = Outcome::Returned; // why Record asked to stop
    Digest digest;
    GuestJumpFrame* frame = nullptr; // last frame that called setjmp
    CpuContext frameContext{};
};
extern Trial g_trial;
extern bool g_dump;
extern uint32_t g_patience; // raises the limits for a second look
inline constexpr uint32_t kMaxEvents = 48;
inline constexpr uint32_t kMaxStores = 4096;

// what the callee has to do next
enum class After { Return, Throw, Stop };
// adds one thing the guest code did that the rest of the program can see.
// context is null where the callee doesn't get one: its registers needn't be written back there.
After Record(Event kind, uint64_t id, const void* data, size_t size, const CpuContext* context);
// what a callee may leave behind in registers and memory
void Answer(CpuContext* context);
// ends the run here. the frames are dropped, not unwound. not from a trap
[[noreturn]] void Finish(Outcome outcome);
// unwinds to the test through every frame on the way
[[noreturn]] void Throw();
// for stand-ins called as ordinary functions
void Leave(After after);
void AnswerMemory(const uint64_t* words, size_t count);
// our own arithmetic must not depend on the rounding the guest asked for
struct PlainFloat {
    unsigned saved = __builtin_ia32_stmxcsr();
    PlainFloat() { __builtin_ia32_ldmxcsr(0x1F80); }
    ~PlainFloat() { __builtin_ia32_ldmxcsr(saved); }
};

template <typename Result, typename... Args>
Result Native(const char* name, Args... args) {
    uint64_t words[sizeof...(Args) + 1]{};
    size_t at = 0;
    const auto put = [&](auto value) { __builtin_memcpy(&words[at++], &value, sizeof(value)); };
    (put(args), ...);
    const After after = Record(Event::Native, NameHash(name), words, at * 8, nullptr);
    AnswerMemory(words, at);
    Leave(after);
    if constexpr (!__is_same(Result, void)) {
        const uint64_t random = Random(g_trial.seed, 0x4E41544956450000ull, g_trial.events);
        // half of them small, a result is often a flag or a level
        return static_cast<Result>(random & 0x100 ? random & 1 : GuestWord(Random(random, 0), g_trial.profile));
    }
}
void NativeContext(const char* name, CpuContext* context);

// guest memory: all 4 GiB can be read and written, a page gets its contents from the seed when it is first touched.
// an access over the end goes on at the start, as in the runtime
namespace Memory {
void Reserve();
void Begin(uint64_t seed, unsigned profile);
enum class Fault { Filled, TooMany, Outside };
Fault Touch(uint64_t hostAddress);
void Write(uint32_t guestAddress, uint32_t value); // as the program itself would, big endian
uint64_t Changes(); // digest of every page that no longer has its first contents
void PrintChanges();
void PrintNewChanges(); // since the last time
uint32_t Touched();
} // namespace Memory

// host faults, calls that are recorded at the callee's first byte, and the time limit
namespace Traps {
void Install();
void Watch(unsigned milliseconds);
void Unwatch(); // no time limit until the next run. has to come before every way out of the process
inline constexpr uint32_t kNoFunction = ~0u;
// win64 says how address is called. function may enter itself once, everything else is recorded
Outcome Run(uint32_t function, uint64_t address, bool win64, CpuContext* context);
// numbers of the places that ran in the last run, apart from those that ran in an earlier one that finished
const std::vector<uint32_t>& Places();
const std::vector<uint32_t>& Variants(); // the same for variants
void NewItem(); // forgets the earlier runs
bool Broken(); // after a crash nothing in this process can be trusted
// marks code in which a run can't be abandoned
struct Busy {
    Busy();
    ~Busy();
};
} // namespace Traps

void ResetStandIns();
void Publish();
bool PrintTables(const char* path);
struct Guarded {
    uint32_t address;
    uint64_t entry;
};
const Guarded* GuardedEntries(size_t& count);
uint32_t FunctionAt(uint64_t hostAddress); // kNoFunction when it isn't one
bool RunDsp(const char* programs, const char* output, uint64_t trials);

struct Stop {};

} // namespace Exam
