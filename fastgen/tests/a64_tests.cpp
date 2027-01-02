// runs the emitted arm64 code on this machine and compares every bit with plain c++
#include "a64.h"
#include "guest_float.h"
#include "programs.h"
#include <arm_neon.h>
#include <array>
#include <cstdio>
#include <functional>
#include <optional>
#include <span>
#include <sys/mman.h>
#ifdef __APPLE__
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#endif

// the tables of the runtime: host address minus guest address plus one, 0 = ask the runtime
namespace MemoryInline {
uintptr_t g_fullReadablePageBias[4096];
uintptr_t g_fullWritablePageBias[4096];
} // namespace MemoryInline

// ---- helpers behind wrappers_arm64.S
namespace {
struct Event {
    sv helper;
    u32 address;
    u64 value;
    bool operator==(const Event &) const = default;
};
std::vector<Event> events; // every access the runtime was asked for
int exactCalls = 0;        // float helpers

// what a c++ function may do to the registers
void trash() {
#define VEC(n) "dup v" #n ".2d, x0\n"
#define INT(n) "mov x" #n ", x0\n"
    asm volatile("mov x0, #-7\n" VEC(0) VEC(1) VEC(2) VEC(3) VEC(4) VEC(5) VEC(6) VEC(7) VEC(16) VEC(17) VEC(18) VEC(19)
                     VEC(20) VEC(21) VEC(22) VEC(23) VEC(24) VEC(25) VEC(26) VEC(27) VEC(28) VEC(29) VEC(30) VEC(31)
                         INT(1) INT(2) INT(3) INT(4) INT(5) INT(6) INT(7) INT(8) INT(9) INT(10) INT(11) INT(12) INT(13)
                             INT(14) INT(15) INT(16) INT(17)::
                     : "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14",
                       "x15", "x16", "x17", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v16", "v17", "v18", "v19",
                       "v20", "v21", "v22", "v23", "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31");
#undef INT
#undef VEC
}

// a register of a device, different for every address
u64 device(sv helper, u32 address, int size) {
    u64 x = (u64(address) + 1) * 0x9e3779b97f4a7c15;
    x = (x ^ x >> 29) >> (64 - size * 8);
    events.push_back({helper, address, x});
    return x;
}
template <class T> T exact(u64 bits) {
    ++exactCalls;
    return value<T>(bits);
}
} // namespace

extern "C" {
#define BINARY(name, sub)                                                                                              \
    float fgc_##name##s(float a, float b) {                                                                            \
        trash();                                                                                                       \
        return exact<float>(guest::singles(sub, u32(raw(a)), u32(raw(b))));                                            \
    }                                                                                                                  \
    double fgc_##name##d(double a, double b) {                                                                         \
        trash();                                                                                                       \
        return exact<double>(guest::doubles(sub, raw(a), raw(b)));                                                     \
    }                                                                                                                  \
    float fgc_##name##r(double a, double b) {                                                                          \
        trash();                                                                                                       \
        return exact<float>(guest::rounded(sub, raw(a), raw(b)));                                                      \
    }                                                                                                                  \
    float32x2_t fgc_p##name(float32x2_t a, float32x2_t b) {                                                            \
        trash();                                                                                                       \
        return exact<float32x2_t>(guest::pairs(sub, raw(a), raw(b)));                                                  \
    }
BINARY(add, 0)
BINARY(sub, 1)
BINARY(mul, 2)
BINARY(div, 3)
#define FUSED(name, subtract, negate)                                                                                  \
    float fgc_##name(float a, float c, float b) {                                                                      \
        trash();                                                                                                       \
        return exact<float>(guest::fused(u32(raw(a)), u32(raw(c)), u32(raw(b)), subtract, negate));                    \
    }
FUSED(fmas, false, false)
FUSED(fmss, true, false)
FUSED(fnmas, false, true)
FUSED(fnmss, true, true)
#define FUSED_PAIR(name, subtract)                                                                                     \
    float32x2_t fgc_##name(float32x2_t a, float32x2_t c, float32x2_t b) {                                              \
        trash();                                                                                                       \
        return exact<float32x2_t>(guest::fusedPairs(raw(a), raw(c), raw(b), subtract));                                \
    }
FUSED_PAIR(pmadd, false)
FUSED_PAIR(pmsub, true)
#define CONVERT(name, from, to, function)                                                                              \
    to fgc_##name(from a) {                                                                                            \
        trash();                                                                                                       \
        return exact<to>(guest::function(raw(a)));                                                                     \
    }
CONVERT(widen, float, double, widen)
CONVERT(forces, double, float, toSingle)
CONVERT(f25, double, double, force25)
CONVERT(narrow, double, float, narrow)
CONVERT(cvs, double, u32, stored)
#define ACCESS(bits, type)                                                                                             \
    void fgc_w##bits(u32 a, type v) {                                                                                  \
        trash();                                                                                                       \
        events.push_back({"w" #bits, a, uint##bits##_t(v)});                                                           \
    }                                                                                                                  \
    void fgc_m##bits(u32 a, type v) {                                                                                  \
        trash();                                                                                                       \
        events.push_back({"m" #bits, a, uint##bits##_t(v)});                                                           \
    }                                                                                                                  \
    type fgc_r##bits(u32 a) {                                                                                          \
        trash();                                                                                                       \
        return type(device("r" #bits, a, bits / 8));                                                                   \
    }
ACCESS(8, u32)
ACCESS(16, u32)
ACCESS(32, u32)
ACCESS(64, u64)
void fgc_l(u32 a, u32 *words, u32 count) {
    trash();
    for (u32 i = 0; i < count; ++i)
        words[i] = u32(device("l", a + 4 * i, 4));
}
void fgc_s(u32 a, const u32 *words, u32 count) {
    trash();
    for (u32 i = 0; i < count; ++i)
        events.push_back({"s", a + 4 * i, words[i]});
}
double fgc_psql(u32 a) {
    trash();
    return value<double>(device("psql", a, 8));
}
void fgc_psqst(u32 a, double v) {
    trash();
    events.push_back({"psqst", a, raw(v)});
}
void fgc_psqscp(u32 a, double v) {
    trash();
    events.push_back({"psqscp", a, raw(v)});
}
// the runtime goes on with the same frame after every jump that lands in it
void fgc_jumprun(void *context, void (*body)(void *, void *)) {
    trash();
    u64 frame = 0x5150;
    body(context, &frame);
    body(context, &frame);
}

// ---- functions the tests call
u64 mix(u32 a, u32 b, u32 c) {
    trash();
    return 0xdead000000000000 | u32(a * 31 + (b ^ c >> 3) + 7); // only the low half is a result
}
u64 recorded[20]; // eight of each kind, then the stack as it is
void record(u64 a, u64 b, u64 c, u64 d, u64 e, u64 f, u64 g, u64 h, double p, double q, double r, double s, double t,
            double u, double v, double w, u64 i, u64 j, u64 k, u64 l) {
    const u64 all[] = {a,      b,      c,      d,      e,      f,      g,      h,      raw(p), raw(q),
                       raw(r), raw(s), raw(t), raw(u), raw(v), raw(w), i,      j,      k,      l};
    std::memcpy(recorded, all, sizeof all);
    trash();
}
double crowd(u32 a, double p, u64 b, float q, u32 c, u32 d, double r, u64 e, float s, u32 f, double t, u32 g, u64 h,
             double u, u32 i, float v, double w, float x, u64 j, double y, u32 k, float z) {
    u64 sum = 0;
    auto add = [&](auto n) { sum = sum * 31 + raw(n); };
    add(a), add(p), add(b), add(q), add(c), add(d), add(r), add(e), add(s), add(f), add(t), add(g), add(h), add(u);
    add(i), add(v), add(w), add(x), add(j), add(y), add(k), add(z);
    trash();
    return value<double>(sum);
}
float half(double) {
    trash();
    return 0.5f;
}
void changeFprs(Context *context) {
    trash();
    for (double &x : context->fpr)
        x = -1.5;
}
void fillWords(u32 *words, u32 count) {
    trash();
    for (u32 i = 0; i < count; ++i)
        words[i] = 0x1000 + i;
}
u32 indirect(u64 (*function)(u32, u32, u32), u64 *slot, u32 x) {
    trash();
    *slot = x;
    return u32(function(x, 2, 3));
}

// calls a function with every register set, in the guest's float mode, and returns all of them.
// x[29] of the result is what the stack frame is off by
struct Registers {
    u64 x[32], d[32];
};
void callRegisters(const void *function, const Registers *in, Registers *out) __asm__("call_registers");
}
static_assert(offsetof(Registers, d) == 256);
asm(R"(
.text
.p2align 4
.globl call_registers
call_registers:
    stp x29, x30, [sp, #-192]!
    mov x29, sp
    stp x19, x20, [sp, #16]
    stp x21, x22, [sp, #32]
    stp x23, x24, [sp, #48]
    stp x25, x26, [sp, #64]
    stp x27, x28, [sp, #80]
    stp d8, d9, [sp, #96]
    stp d10, d11, [sp, #112]
    stp d12, d13, [sp, #128]
    stp d14, d15, [sp, #144]
    mrs x9, fpcr
    stp x2, x9, [sp, #160]
    orr x9, x9, #0x1000000
    msr fpcr, x9
    mov x16, x0
    mov x17, x1
    ldp d0, d1, [x17, #256]
    ldp d2, d3, [x17, #272]
    ldp d4, d5, [x17, #288]
    ldp d6, d7, [x17, #304]
    ldp d8, d9, [x17, #320]
    ldp d10, d11, [x17, #336]
    ldp d12, d13, [x17, #352]
    ldp d14, d15, [x17, #368]
    ldp d16, d17, [x17, #384]
    ldp d18, d19, [x17, #400]
    ldp d20, d21, [x17, #416]
    ldp d22, d23, [x17, #432]
    ldp d24, d25, [x17, #448]
    ldp d26, d27, [x17, #464]
    ldp d28, d29, [x17, #480]
    ldp d30, d31, [x17, #496]
    ldp x0, x1, [x17]
    ldp x2, x3, [x17, #16]
    ldp x4, x5, [x17, #32]
    ldp x6, x7, [x17, #48]
    ldp x8, x9, [x17, #64]
    ldp x10, x11, [x17, #80]
    ldp x12, x13, [x17, #96]
    ldp x14, x15, [x17, #112]
    ldp x19, x20, [x17, #152]
    ldp x21, x22, [x17, #168]
    ldp x23, x24, [x17, #184]
    ldp x25, x26, [x17, #200]
    ldp x27, x28, [x17, #216]
    blr x16
    ldr x16, [sp, #160]
    stp d0, d1, [x16, #256]
    stp d2, d3, [x16, #272]
    stp d4, d5, [x16, #288]
    stp d6, d7, [x16, #304]
    stp d8, d9, [x16, #320]
    stp d10, d11, [x16, #336]
    stp d12, d13, [x16, #352]
    stp d14, d15, [x16, #368]
    stp d16, d17, [x16, #384]
    stp d18, d19, [x16, #400]
    stp d20, d21, [x16, #416]
    stp d22, d23, [x16, #432]
    stp d24, d25, [x16, #448]
    stp d26, d27, [x16, #464]
    stp d28, d29, [x16, #480]
    stp d30, d31, [x16, #496]
    stp x0, x1, [x16]
    stp x2, x3, [x16, #16]
    stp x4, x5, [x16, #32]
    stp x6, x7, [x16, #48]
    stp x8, x9, [x16, #64]
    stp x10, x11, [x16, #80]
    stp x12, x13, [x16, #96]
    stp x14, x15, [x16, #112]
    stp x19, x20, [x16, #152]
    stp x21, x22, [x16, #168]
    stp x23, x24, [x16, #184]
    stp x25, x26, [x16, #200]
    stp x27, x28, [x16, #216]
    mov x17, sp
    sub x17, x29, x17
    str x17, [x16, #232]
    ldr x9, [sp, #168]
    msr fpcr, x9
    ldp x19, x20, [sp, #16]
    ldp x21, x22, [sp, #32]
    ldp x23, x24, [sp, #48]
    ldp x25, x26, [sp, #64]
    ldp x27, x28, [sp, #80]
    ldp d8, d9, [sp, #96]
    ldp d10, d11, [sp, #112]
    ldp d12, d13, [sp, #128]
    ldp d14, d15, [sp, #144]
    ldp x29, x30, [sp], #192
    ret
)");

#define WRAPPERS(X)                                                                                                    \
    X(adds) X(subs) X(muls) X(divs) X(addd) X(subd) X(muld) X(divd) X(addr) X(subr) X(mulr) X(divr) X(fmas) X(fmss)    \
    X(fnmas) X(fnmss) X(padd) X(psub) X(pmul) X(pdiv) X(pmadd) X(pmsub) X(widen) X(forces) X(f25) X(narrow) X(cvs)     \
    X(w8) X(w16) X(w32) X(w64) X(m8) X(m16) X(m32) X(m64) X(r8) X(r16) X(r32) X(r64) X(psql) X(psqst) X(psqscp) X(l4)  \
    X(l8) X(s4) X(s8)
#define DECLARE(name) extern "C" void fgs_##name();
WRAPPERS(DECLARE)
extern "C" void fg_enter();

namespace {
const std::map<std::string, const void *> &externals() {
#define ENTRY(name) {"fgs_" #name, reinterpret_cast<const void *>(&fgs_##name)},
#define FUNCTION(name) {#name, reinterpret_cast<const void *>(&name)}
    static const std::map<std::string, const void *> table{
        WRAPPERS(ENTRY) FUNCTION(fg_enter), FUNCTION(fgc_jumprun), FUNCTION(mix),       FUNCTION(record), FUNCTION(crowd),
        FUNCTION(half), FUNCTION(changeFprs), FUNCTION(fillWords), FUNCTION(indirect)};
    return table;
}

struct Registered { // the registers a callee has to keep
    Registers in{}, out{};
    Registered() {
        std::mt19937_64 random(7);
        for (u64 &x : in.x)
            x = random();
        for (u64 &x : in.d)
            x = random();
    }
    void call(const void *function) { callRegisters(function, &in, &out); }
    void keeps(u64 ints, u64 floats, const std::string &where) const {
        for (int i = 0; i < 32; ++i) {
            if (ints >> i & 1 && in.x[i] != out.x[i])
                throw std::runtime_error(where + " changed x" + std::to_string(i));
            if (floats >> i & 1 && in.d[i] != out.d[i])
                throw std::runtime_error(where + " changed d" + std::to_string(i));
        }
        check(!out.x[29], where + " moved the stack");
    }
};

// ---- guest memory. a page of the tables is 1 mib
constexpr u32 table = 1 << 20;
#ifdef __APPLE__
constexpr u64 flat = 0x80ull << 32;
#else
constexpr u64 flat = 0x10ull << 32;
#endif
u8 *host(u32 address) { return reinterpret_cast<u8 *>(flat + address); }

u8 *map(u64 at, size_t size) {
    auto *wanted = reinterpret_cast<u8 *>(at);
    int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;
#ifdef MAP_FIXED_NOREPLACE
    flags |= at ? MAP_FIXED_NOREPLACE : 0;
#endif
    void *got = mmap(wanted, size, PROT_READ | PROT_WRITE, flags, -1, 0);
    check(got != MAP_FAILED && (!at || got == wanted), "guest memory");
    return static_cast<u8 *>(got);
}

// the parts programs touch, with something around them
std::vector<std::span<u8>> windows;
Bytes copyWindows() {
    Bytes all;
    for (auto window : windows)
        all.insert(all.end(), window.begin(), window.end());
    return all;
}
void putWindows(const Bytes &all) {
    size_t at = 0;
    for (auto window : windows) {
        std::memcpy(window.data(), &all[at], window.size());
        at += window.size();
    }
}

// 0x800-0x803 and both ends of the guest space are ordinary memory, 0x802 can only be read.
// 0x900 and 0x901 are neighbours for reads, but writes go to places that are not next to each other.
// everything else belongs to the runtime, like 0xcc0
void mapGuest() {
    constexpr size_t spare = 0x4000;
    auto bias = [](const u8 *memory, u32 guest) { return uintptr_t(memory) - guest + 1; };
    auto pages = [&](uintptr_t *biases, u32 first, int count, u64 value) {
        std::fill_n(biases + first, count, uintptr_t(value));
    };
    using namespace MemoryInline;
    map(flat, table);
    map(flat + 0x80000000, 4 * table);
    map(flat + 0xfff00000, table + spare);
    for (auto *biases : {g_fullReadablePageBias, g_fullWritablePageBias}) {
        pages(biases, 0, 1, flat + 1);
        pages(biases, 0x800, 4, flat + 1);
        pages(biases, 0xfff, 1, flat + 1);
    }
    g_fullWritablePageBias[0x802] = 0;
    u8 *const reads = map(0, 2 * table + spare);
    pages(g_fullReadablePageBias, 0x900, 2, bias(reads, 0x90000000));
    u8 *const first = map(0, table + spare), *const second = map(0, table + spare);
    g_fullWritablePageBias[0x900] = bias(first, 0x90000000);
    g_fullWritablePageBias[0x901] = bias(second, 0x90100000);

    windows = {{host(0), 0x200},
               {host(ram - 0x100), 2 * page + 0x200},
               {host(0x800fff00), 0x200},
               {host(0x801fff00), 0x200},
               {host(0xfffffe00), 0x240},
               {reads + table - 0x100, 0x200},
               {first + table - 0x100, 0x200},
               {second, 0x100}};
    std::mt19937 random(5);
    for (auto window : windows)
        for (u8 &x : window)
            x = u8(random());
}

// ---- everything a program starts with and leaves behind
constexpr int inputs = 8, outputs = 512;
struct State {
    Context context;
    u64 in[inputs]{}, out[outputs]{};
};
constexpr int inAt = sizeof(Context), outAt = inAt + inputs * 8;
static_assert(offsetof(State, in) == inAt && offsetof(State, out) == outAt);

State randomState(u32 seed) {
    std::mt19937_64 random(seed);
    State state;
    u64 words[sizeof(State) / 8];
    for (u64 &x : words)
        x = random();
    std::memcpy(&state, words, sizeof state);
    return state;
}

// ---- what the ops have to do
bool ordered(int code, int order) { // 2 = one is no number
    switch (code) {
    case C_A: return order == 1;
    case C_AE: return order == 0 || order == 1;
    case C_B: return order == -1 || order == 2;
    case C_BE: return order != 1;
    case C_FEQ: return order == 0;
    case C_FNE: return order != 0;
    case C_P: return order == 2;
    case C_P ^ 1: return order != 2;
    }
    throw std::runtime_error("float condition");
}

struct Model : Interpreter {
    Bytes arrays;
    Model(const Code &program, void *context) : Interpreter(program, context, flat), arrays(size_t(program.arrBytes)) {}

    // the place of an access, or null when the runtime has to do it
    static u8 *place(u32 at, int size, bool writes, bool fixed) {
        const uintptr_t bias = (writes ? MemoryInline::g_fullWritablePageBias : MemoryInline::g_fullReadablePageBias)[at / table];
        const bool crosses = at % table + u32(size) > table;
        const bool unaligned = size < 8 && at % u32(size);
        if (!bias || ((writes || size > 8) && (crosses || (unaligned && !fixed))))
            return nullptr;
        return reinterpret_cast<u8 *>(bias - 1 + at);
    }
    static u64 get(const u8 *at, int size) {
        u64 x = 0;
        for (int i = 0; i < size; ++i)
            x = x << 8 | at[i];
        return x;
    }
    static void put(u8 *at, int size, u64 x) {
        for (int i = size; i-- > 0; x >>= 8)
            at[i] = u8(x);
    }
    static u64 readSlow(u32 at, int size) {
        return size == 1 ? fgc_r8(at) : size == 2 ? fgc_r16(at) : size == 4 ? fgc_r32(at) : fgc_r64(at);
    }
    static void writeSlow(u32 at, int size, u64 x) {
        if (size == 1)
            fgc_m8(at, u32(x));
        else if (size == 2)
            fgc_m16(at, u32(x));
        else if (size == 4)
            fgc_m32(at, u32(x));
        else
            fgc_m64(at, x);
    }
    u64 read(const Op &o, u32 at) override {
        const u8 *from = place(at, o.sz, false, o.a < 0);
        return from ? get(from, o.sz) : readSlow(at, o.sz);
    }
    void write(const Op &o, u32 at, u64 x) override {
        if (!(o.fl & (F_CHK | F_HOST)))
            return put(host(at), o.sz, x);
        if (u8 *to = place(at, o.sz, true, o.a < 0 && !(o.fl & F_HOST && o.c >= 0)))
            put(to, o.sz, x);
        else
            writeSlow(at, o.sz, x);
    }
    void words(const Op &o) {
        const u32 at = address(o);
        const int count = o.sz / 4;
        u32 list[8];
        u8 *memory = place(at, o.sz, o.code == O_STW, o.a < 0);
        if (o.code == O_LDW) {
            if (memory)
                for (int i = 0; i < count; ++i)
                    list[i] = u32(get(memory + i * 4, 4));
            else if (count == 2) {
                const u64 both = fgc_r64(at);
                list[0] = u32(both >> 32);
                list[1] = u32(both);
            } else
                fgc_l(at, list, u32(count));
            for (int i = 0; i < count; ++i)
                set(code.args[o.args + i], list[i]);
            return;
        }
        for (int i = 0; i < count; ++i)
            list[i] = u32(v[code.args[o.args + i]]);
        if (memory)
            for (int i = 0; i < count; ++i)
                put(memory + i * 4, 4, list[i]);
        else if (count == 2)
            fgc_m64(at, u64(list[0]) << 32 | list[1]);
        else
            fgc_s(at, list, u32(count));
    }
    bool taken(const Op &o) const override {
        if (o.code == O_BRF)
            return floats(o);
        if (o.code == O_BSLOT)
            return holds(o.sub, 1, u32(o.imm), false, false);
        return Interpreter::taken(o);
    }
    static const guest::Format &format(const Op &o) { return o.sz == 8 ? guest::full : guest::single; }
    bool floats(const Op &o) const { return ordered(o.sub, guest::order(format(o), v[o.a], v[o.b])); }

    void other(const Op &o) override {
        const bool wide = o.sz == 8;
        const u64 a = o.a < 0 ? 0 : v[o.a], b = o.b < 0 ? 0 : v[o.b], c = o.c < 0 ? 0 : v[o.c];
        constexpr u64 signs = 0x8000000080000000;
        switch (o.code) {
        case O_NOP:
        case O_WIT: break;
        case O_SETF: set(o.d, floats(o)); break;
        case O_CRF: {
            const int order = guest::order(format(o), b, c);
            const u32 field = order == 2 ? 1 : order ? order > 0 ? 4 : 8 : 2;
            set(o.d, (u32(a) & ~(0xfu << o.lab)) | field << o.lab);
            break;
        }
        case O_FMOV: set(o.d, a); break;
        case O_FZERO: set(o.d, 0); break;
        case O_MOVD:
        case O_MOVR: set(o.d, wide ? a : u32(a)); break;
        case O_FNEG: set(o.d, wide ? a ^ 1ull << 63 : a ^ 1u << 31); break;
        case O_FABS: set(o.d, wide ? a & ~(1ull << 63) : a & ~u64(1u << 31)); break;
        case O_PNEG: set(o.d, a ^ signs); break;
        case O_PABS: set(o.d, a & ~signs); break;
        case O_SS2SD: set(o.d, guest::toDouble(u32(a))); break;
        case O_SD2SS:
        case O_FORCES: set(o.d, guest::toSingle(a)); break;
        case O_WIDEN: set(o.d, guest::widen(u32(a))); break;
        case O_F25: set(o.d, guest::force25(a)); break;
        case O_CVS: set(o.d, guest::stored(a)); break;
        case O_NARROW: set(o.d, guest::narrow(a)); break;
        case O_FBIN:
            set(o.d, o.fl & F_PURE  ? guest::native(format(o), o.sub, a, b)
                     : o.fl & F_MIN ? guest::rounded(o.sub, a, b)
                     : wide         ? guest::doubles(o.sub, a, b)
                                    : guest::singles(o.sub, u32(a), u32(b)));
            break;
        case O_FMAS: set(o.d, guest::fused(u32(a), u32(b), u32(c), o.fl & F_SUBT, o.fl & F_NEG)); break;
        case O_PBIN: set(o.d, guest::pairs(o.sub, a, b)); break;
        case O_PFMA: set(o.d, guest::fusedPairs(a, b, c, o.fl & F_SUBT)); break;
        case O_GETPS0: set(o.d, a >> 32); break;
        case O_BC0: set(o.d, (a >> 32) * 0x100000001); break;
        case O_BC1: set(o.d, u64(u32(a)) * 0x100000001); break;
        case O_PACK:
        case O_PACKI: set(o.d, a << 32 | u32(b)); break;
        case O_MERGE: set(o.d, u64(u32(o.sub & 2 ? a : a >> 32)) << 32 | u32(o.sub & 1 ? b : b >> 32)); break;
        case O_LDPAIR: {
            const u32 at = address(o);
            const u8 *from = place(at, 8, false, o.a < 0);
            set(o.d, from ? get(from, 8) : raw(fgc_psql(at)));
            break;
        }
        case O_STPAIR: {
            const u32 at = address(o);
            if (u8 *to = place(at, 8, true, o.a < 0))
                put(to, 8, guest::flushedPair(b));
            else
                fgc_psqst(at, value<double>(b));
            break;
        }
        case O_STSCP: {
            const u32 at = address(o);
            const u32 bits = guest::exponentOf(b) <= 896 ? u32(b >> 32) & 0x80000000 : guest::topBits(b);
            if (u8 *to = place(at, 8, true, o.a < 0))
                put(to, 8, bits * 0x100000001);
            else
                fgc_psqscp(at, value<double>(b));
            break;
        }
        case O_LDW:
        case O_STW: words(o); break;
        case O_STS: std::memcpy(&arrays.at(size_t(o.imm)), &v[o.a], o.sz); break;
        case O_LDS: {
            u64 x = 0;
            std::memcpy(&x, &arrays.at(size_t(o.imm)), wide ? 8 : 4);
            set(o.d, x);
            break;
        }
        case O_HCALL: {
            check(code.syms.at(size_t(o.imm)) == "mix", "interpreter call");
            const int *list = &code.args[o.args];
            const u64 result = mix(u32(v[list[0]]), u32(v[list[1]]), u32(v[list[2]]));
            if (o.d >= 0)
                set(o.d, result);
            break;
        }
        default: Interpreter::other(o);
        }
    }
};

// ---- emitted code
struct Emitted {
    Obj object;
    struct Function {
        Func made; // after the backend worked on it
        std::vector<int> loc;
        std::vector<u8> raw;
        u64 used;
    };
    std::vector<Function> functions;
};

Emitted emit(const std::vector<Code> &functions) {
    Emitted result;
    Obj &o = result.object;
    for (const Code &code : functions) {
        Code copy = code;
        ArmBack back(copy, o);
        back.run();
        result.functions.push_back({copy, back.loc, back.raw, back.used});
        check(o.frames.size() == result.functions.size() && o.frames.back().end == o.text.size(), "frames");
        o.guards(o.frames.size() - 1); // checks the frame
    }
    return result;
}

// a loaded object: text, jumps to functions outside its reach, and its data in memory that stays writable
class Image {
    static constexpr size_t size = 4 << 20, dataSize = 1 << 16;
    static u8 *memory() {
        static u8 *const at = [] {
            int flags = MAP_PRIVATE | MAP_ANONYMOUS;
#ifdef __APPLE__
            flags |= MAP_JIT;
#endif
            void *got = mmap(nullptr, size, PROT_READ | PROT_WRITE | PROT_EXEC, flags, -1, 0);
            check(got != MAP_FAILED, "executable memory");
            return static_cast<u8 *>(got);
        }();
        return at;
    }
    static u8 *dataMemory() {
        static u8 *const at = [] {
            void *got = mmap(memory() + size, dataSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            check(got != MAP_FAILED, "data memory");
            return static_cast<u8 *>(got);
        }();
        const i64 distance = at - memory();
        check(distance < i64(1) << 31 && distance > -(i64(1) << 31), "data out of reach");
        return at;
    }
    static void writable(bool on) {
#ifdef __APPLE__
        pthread_jit_write_protect_np(!on);
#else
        (void)on;
#endif
    }
    static void relocate(const Reloc &r, u8 *at, u64 to) {
        u32 code;
        std::memcpy(&code, at, 4);
        to += r.addend;
        switch (r.type) {
        case BRANCH26: {
            const i64 distance = i64(to - u64(at));
            check(!(distance & 3) && distance < 1 << 27 && distance >= -(1 << 27), "branch distance");
            code |= u32(distance >> 2) & 0x3ffffff;
            break;
        }
        case PAGE21: {
            const u64 pages = (to >> 12) - (u64(at) >> 12);
            code |= u32(pages & 3) << 29 | u32(pages >> 2 & 0x7ffff) << 5;
            break;
        }
        case PAGEOFF12: code |= u32(to & 0xfff) << 10; break;
        case ADDR64: std::memcpy(at, &to, 8); return;
        default: throw std::runtime_error("relocation type");
        }
        std::memcpy(at, &code, 4);
    }
    std::map<std::string, u8 *> symbols;

  public:
    explicit Image(const Obj &o) {
        u8 *const text = memory(), *const data = dataMemory(), *next = text;
        writable(true);
        auto place = [&](const Bytes &bytes) {
            next = text + ((next - text + 15) & ~15);
            check(next + bytes.size() < text + size, "image size");
            if (!bytes.empty())
                std::memcpy(next, bytes.data(), bytes.size());
            return std::exchange(next, next + bytes.size());
        };
        place(o.text);
        u8 *const constants = place(object_constants());
        check(o.data.size() <= dataSize, "image data");
        if (!o.data.empty())
            std::memcpy(data, o.data.data(), o.data.size());
        const auto definitions = o.definitions();
        std::vector<u8 *> address(o.names.size());
        for (size_t i = 0; i < o.names.size(); ++i) {
            if (definitions[i] >= 0) {
                address[i] = symbols[o.names[i]] = text + definitions[i];
                continue;
            }
            auto found = externals().find(o.names[i]);
            check(found != externals().end(), "unknown symbol " + o.names[i]);
            Bytes jump;
            append_value(jump, 0x58000050u); // ldr x16, the address behind these two
            append_value(jump, 0xd61f0200u); // br x16
            append_value(jump, u64(found->second));
            address[i] = place(jump);
        }
        auto target = [&](u32 symbol) {
            return symbol == SYM_CONST  ? constants
                   : symbol == SYM_DATA ? data
                   : symbol == SYM_TEXT ? text
                                        : address.at(symbol);
        };
        for (const Reloc &r : o.rt)
            relocate(r, text + r.off, u64(target(r.sym)));
        for (const Reloc &r : o.rd)
            relocate(r, data + r.off, u64(target(r.sym)));
        writable(false);
#ifdef __APPLE__
        sys_icache_invalidate(text, size_t(next - text));
#else
        __builtin___clear_cache(reinterpret_cast<char *>(text), reinterpret_cast<char *>(next));
#endif
    }
    void call(const std::string &name, void *context) const {
        static Registered registers;
        registers.in.x[0] = u64(context);
        registers.call(symbols.at(name));
        registers.keeps(0x1ff80000, 0xff00, name);
    }
};

std::string hex(u64 x) {
    char text[20];
    std::snprintf(text, sizeof text, "%llx", static_cast<unsigned long long>(x));
    return text;
}
std::string describe(const std::vector<Event> &list) {
    std::string text;
    for (const Event &e : list)
        text += " " + std::string(e.helper) + "(" + hex(e.address) + ", " + hex(e.value) + ")";
    return text;
}

// one function that is loaded once and started many times. only the newest program can run
class Program {
    Code code;
    Emitted emitted;
    Image image;
    bool memory = false;

  public:
    explicit Program(const Code &program) : code(program), emitted(emit({program})), image(emitted.object) {
        for (const Op &o : code.ops)
            memory |= o.code == O_STG || o.code == O_STW || o.code == O_STPAIR || o.code == O_STSCP;
    }
    const Emitted::Function &made() const { return emitted.functions[0]; }
    const Obj &object() const { return emitted.object; }

    // reads = false ignores those of values nobody looks at
    void compare(const State &start, bool reads = true, const std::function<std::string(int)> &label = {}) const {
        auto finish = [&] {
            auto seen = std::exchange(events, {});
            if (!reads)
                std::erase_if(seen, [](const Event &e) { return e.helper[0] == 'r' || e.helper == "l" || e.helper == "psql"; });
            return seen;
        };
        const Bytes before = memory ? copyWindows() : Bytes{};
        events.clear();
        State wanted = start, actual = start;
        Model(code, &wanted).run();
        const auto wantedEvents = finish();
        const Bytes wantedBytes = memory ? copyWindows() : Bytes{};
        if (memory)
            putWindows(before);
        image.call("f", &actual);
        const auto actualEvents = finish();
        const Bytes actualBytes = memory ? copyWindows() : Bytes{};
        if (memory)
            putWindows(before);

        u32 x[sizeof(State) / 4], y[sizeof(State) / 4];
        std::memcpy(x, &actual, sizeof x);
        std::memcpy(y, &wanted, sizeof y);
        for (int i = 0; i < int(std::size(x)); ++i)
            if (x[i] != y[i])
                throw std::runtime_error("context word " + std::to_string(i * 4) + (label ? " " + label(i * 4) : "") +
                                         " is " + hex(x[i]) + ", not " + hex(y[i]));
        if (actualEvents != wantedEvents)
            throw std::runtime_error("asked for" + describe(actualEvents) + ", not" + describe(wantedEvents));
        if (actualBytes != wantedBytes) {
            const size_t at = size_t(std::mismatch(actualBytes.begin(), actualBytes.end(), wantedBytes.begin()).first -
                                     actualBytes.begin());
            throw std::runtime_error("byte " + std::to_string(at) + " of memory is " + hex(actualBytes[at]) + ", not " +
                                     hex(wantedBytes[at]));
        }
    }
};

// ---- building programs
struct Kind {
    bool fp;
    u8 size;
    bool operator==(const Kind &) const = default;
};
constexpr Kind word{false, 4}, wide{false, 8}, real4{true, 4}, real8{true, 8};

int loadAt(Code &code, Kind kind, int offset) {
    const int v = code.value(kind.fp, kind.size);
    Op &o = code.op(O_LDC, v);
    o.imm = offset;
    o.sz = kind.size;
    return v;
}
void storeAt(Code &code, int v, int offset) {
    Op &o = code.op(O_STC, -1, v);
    o.imm = offset;
    o.sz = code.vr[v].sz;
}

// fills every register with values that are used a lot. what comes after it rarely runs, so that has to live on the
// stack, and whatever a slow path changes shows up in release
struct Pressure {
    static constexpr int intCount = 22, realCount = 30; // three and two more than there are registers
    Code &code;
    std::vector<int> ints, reals;
    Pressure(Code &c, bool on) : code(c) {
        if (!on)
            return;
        for (int i = 0; i < intCount; ++i)
            ints.push_back(code.gpr(i));
        for (int i = 0; i < realCount; ++i)
            reals.push_back(code.fpr(i));
        const int head = code.nlab++;
        code.op(O_LABEL).lab = head;
        release();
        for (int i = 0; i < 3; ++i) { // loops that end right away
            Op &o = code.op(O_BR, -1, ints[0], ints[0]);
            o.sub = C_NE;
            o.lab = head;
        }
        code.warmEnd = int(code.ops.size());
    }
    void release() {
        for (size_t i = 0; i < ints.size(); ++i)
            code.gpr(int(i), ints[i]);
        for (size_t i = 0; i < reals.size(); ++i)
            code.fpr(int(i), reals[i]);
    }
};

using Row = std::vector<u64>;
// every combination, or a fixed choice of them when there are too many
std::vector<Row> combine(const std::vector<Row> &lists, size_t limit) {
    size_t total = 1;
    for (const Row &list : lists)
        total *= list.size();
    std::vector<Row> rows;
    std::mt19937_64 random(3);
    for (size_t i = 0; i < std::min(total, limit); ++i) {
        size_t pick = total <= limit ? i : random() % total;
        Row row;
        for (const Row &list : lists) {
            row.push_back(list[pick % list.size()]);
            pick /= list.size();
        }
        rows.push_back(row);
    }
    return rows;
}

using Emit = std::function<void(Code &, int, const std::vector<int> &)>;
// puts many ops in one program, each with its inputs in registers of its own: untouched, both the same value, and with
// the result in the place of every input it can share. checks that the other inputs survive
class Bench {
    const std::vector<Kind> kinds;
    const std::vector<Row> &rows;
    const bool spilled;
    Code code;
    std::optional<Pressure> pressure;
    int first = 0, next = 0;
    std::vector<std::pair<int, std::string>> names;

    void begin() {
        code = Code();
        pressure.emplace(code, spilled);
        first = int(code.vr.size());
        next = 0;
        names.clear();
    }
    void keep(int v) { storeAt(code, v, outAt + 8 * next++); }
    void place(const std::string &name, const std::optional<Kind> &out, int shared, bool twins, const Emit &emit) {
        names.push_back({next, name + (shared >= 0 ? " over input " + std::to_string(shared) : twins ? " of one value" : "")});
        std::vector<int> in;
        for (size_t i = 0; i < kinds.size(); ++i)
            in.push_back(twins && i == 1 ? in[0] : loadAt(code, kinds[i], inAt + int(i) * 8));
        const int d = !out ? -1 : shared >= 0 ? in[size_t(shared)] : code.value(out->fp, out->size);
        emit(code, d, in);
        if (out)
            keep(d);
        for (int i = 0; i < int(in.size()); ++i)
            if (i != shared)
                keep(in[size_t(i)]);
        if (alone || next + 1 + int(kinds.size()) > outputs || code.ops.size() > 1200)
            flush();
    }

  public:
    bool alone = false, twins = true; // one op in each program, so no store hides another one
    Bench(std::vector<Kind> in, const std::vector<Row> &values, bool stack)
        : kinds(std::move(in)), rows(values), spilled(stack) {
        begin();
    }
    void add(const std::string &name, std::optional<Kind> out, const Emit &emit) {
        place(name, out, -1, false, emit);
        if (twins && kinds.size() > 1 && kinds[0] == kinds[1])
            place(name, out, -1, true, emit);
        for (int i = 0; out && i < int(kinds.size()); ++i)
            if (kinds[size_t(i)] == *out)
                place(name, out, i, false, emit);
    }
    void flush() {
        if (!next)
            return;
        pressure->release();
        code.finish();
        const Program program(code);
        const auto &loc = program.made().loc;
        for (int v = first; v < int(code.vr.size()); ++v)
            check(loc[size_t(v)] == -1 || (loc[size_t(v)] < -1) == spilled,
                  names.front().second + (spilled ? ": not on the stack" : ": not in a register"));
        State start = randomState(u32(code.ops.size()));
        for (const Row &row : rows) {
            std::copy(row.begin(), row.end(), start.in);
            try {
                program.compare(start, true, [&](int offset) {
                    std::string name;
                    for (const auto &[slot, text] : names)
                        if (offset >= outAt + slot * 8)
                            name = text;
                    return "(" + name + ")";
                });
            } catch (const std::exception &error) {
                std::string text = names.front().second + (spilled ? " on the stack," : " in registers,");
                for (u64 x : row)
                    text += " " + hex(x);
                throw std::runtime_error(text + ": " + error.what());
            }
        }
        begin();
    }
};
void bench(const std::vector<Kind> &kinds, const std::vector<Row> &rows, const std::function<void(Bench &)> &fill) {
    for (bool spilled : {false, true}) {
        Bench list(kinds, rows, spilled);
        fill(list);
        list.flush();
    }
}

struct Named {
    u8 sub;
    const char *name;
};

// ---- integers
const Row words{0, 1, 2, 0x1f, 0x20, 0x7f, 0x80, 0xffff, 0x8000, 0x12345678, 0x7fffffff, 0x80000000, 0xfffffffe, 0xffffffff};
const Row longs{0, 1, 0x3f, 0x80000000, 0xffffffff, 0x100000000, 0x123456789abcdef0, 0x7fffffffffffffff,
                0x8000000000000000, 0xffffffff00000000, 0xffffffff80000000, 0xffffffffffffffff};
const Row &list(Kind kind) { return kind.size == 8 ? longs : words; }
// with and without an encoding as an immediate of an addition or a logic op
const i64 immediates[] = {0,      1,      -1,        2,         0xff,       -0x100,     4095,       4096,        -4095,       -4096,
                          4097,   0xfff000, 0xfff001, 0x1000000, 0x55555555, 0x00ff00ff, 0x12345678, -0x12345678, INT32_MAX,   INT32_MIN,
                          INT32_MIN + 1};
const char *const conditionNames[] = {"", "", "b", "ae", "e", "ne", "be", "a", "", "", "p", "np", "l", "ge", "le", "g", "feq", "fne"};
const u8 conditions[] = {C_B, C_AE, C_E, C_NE, C_BE, C_A, C_L, C_GE, C_LE, C_G};

void integerArithmetic() {
    static constexpr Named ops[] = {{A_ADD, "add"}, {A_SUB, "sub"}, {A_AND, "and"}, {A_OR, "or"}, {A_XOR, "xor"}};
    for (Kind kind : {word, wide}) {
        bench({kind, kind}, combine({list(kind), list(kind)}, 200), [&](Bench &b) {
            for (Named op : ops)
                b.add(op.name, kind, [=](Code &code, int d, auto &in) {
                    Op &o = code.op(O_ALU, d, in[0], in[1]);
                    o.sub = op.sub;
                    o.sz = kind.size;
                });
            b.add("multiply", kind, [=](Code &code, int d, auto &in) { code.op(O_IMUL, d, in[0], in[1]).sz = kind.size; });
        });
        bench({kind}, combine({list(kind)}, 99), [&](Bench &b) {
            for (i64 v : immediates) {
                for (Named op : ops)
                    b.add(op.name + (" " + std::to_string(v)), kind, [=](Code &code, int d, auto &in) {
                        Op &o = code.imm(O_ALU, d, in[0], v);
                        o.sub = op.sub;
                        o.sz = kind.size;
                    });
                b.add("multiply " + std::to_string(v), kind,
                      [=](Code &code, int d, auto &in) { code.imm(O_IMUL, d, in[0], v).sz = kind.size; });
            }
            for (u8 op : {O_NOT, O_NEG, O_MOV})
                b.add("op " + std::to_string(op), kind, [=](Code &code, int d, auto &in) { code.op(op, d, in[0]).sz = kind.size; });
        });
    }
    bench({word}, combine({words}, 99), [](Bench &b) {
        for (u8 sub : {E_ZX8, E_ZX16, E_SX8, E_SX16, E_MOV32})
            b.add("extension " + std::to_string(sub), word, [=](Code &code, int d, auto &in) { code.op(O_EXT, d, in[0]).sub = sub; });
        b.add("sign extension", wide, [](Code &code, int d, auto &in) { code.op(O_EXT, d, in[0]).sub = E_SX32; });
        b.add("leading zeros", word, [](Code &code, int d, auto &in) { code.op(O_CLZ, d, in[0]); });
        b.add("address", wide, [](Code &code, int d, auto &in) {
            Op &o = code.op(O_RANGE, d, in[0]);
            o.imm = -0x8000;
            o.lab = 4;
            o.sz = 8;
        });
    });
    bench({wide}, combine({longs}, 99), [](Bench &b) {
        b.add("low half", word, [](Code &code, int d, auto &in) { code.op(O_EXT, d, in[0]).sub = E_MOV32; });
    });
}

void constants() {
    bench({word}, {{0}}, [](Bench &b) {
        for (u32 v : {0u, 1u, 0xffffu, 0x10000u, 0xffff0000u, 0xfffeffffu, 0xffff1234u, 0xffffffffu, 0x55555555u, 0x7fffffffu,
                      0x80000000u, 0x12345678u, 0x0ff00ff0u, 0x80000001u})
            b.add("constant " + hex(v), word, [=](Code &code, int d, auto &) { code.op(O_MOVI, d).imm = v; });
        for (u64 v : {0ull, 0xffffffffull, 0x100000000ull, ~0ull, 0xffffffff00000000ull, 0xffff000000000000ull,
                      0xffff123400005678ull, 0x1234000000005678ull, 0x0000ffff00000000ull, 0xfffffffffffedcbaull, 1ull << 63,
                      0xffffffff80000000ull, 0x123456789abcdef0ull, 0xffff00000000ffffull, 0xfffffffffffffffeull})
            b.add("constant " + hex(v), wide, [=](Code &code, int d, auto &) {
                Op &o = code.op(O_MOVI, d);
                o.imm = i64(v);
                o.sz = 8;
            });
        int offset = 24 * 4; // registers that nobody has
        for (u32 v : {0u, 1u, 0xffffffffu, 0x12345678u})
            b.add("stored constant " + hex(v), {}, [=, at = offset += 4](Code &code, int, auto &) {
                Op &o = code.op(O_STCI);
                o.lab = at;
                o.imm = i64(v);
            });
    });
}

void shifts() {
    static constexpr Named ops[] = {{S_ROL, "rol"}, {S_SHL, "shl"}, {S_SHR, "shr"}, {S_SAR, "sar"}};
    for (Kind kind : {word, wide}) {
        bench({kind}, combine({list(kind)}, 99), [&](Bench &b) {
            for (Named op : ops)
                for (int count : {0, 1, 7, 8, 16, 31, 32, 33, 63})
                    if (count < kind.size * 8)
                        b.add(op.name + (" " + std::to_string(count)), kind, [=](Code &code, int d, auto &in) {
                            Op &o = code.op(O_SH, d, in[0]);
                            o.sub = op.sub;
                            o.imm = count;
                            o.sz = kind.size;
                        });
        });
        Row counts{0, 1, 7, 31, 32, 33, 63, 64, 65, 0xffffffe0, 0xffffffff};
        bench({kind, word}, combine({list(kind), counts}, 999), [&](Bench &b) {
            for (Named op : ops)
                for (bool six : {false, true})
                    if (!six || (op.sub != S_ROL && kind == word))
                        b.add(op.name + std::string(six ? " by six bits" : " by a value"), kind, [=](Code &code, int d, auto &in) {
                            Op &o = code.op(O_SHV, d, in[0], in[1]);
                            o.sub = op.sub;
                            o.fl = six ? F_CHK : 0;
                            o.sz = kind.size;
                        });
        });
    }
}

// fills in the second operand: a value, an immediate, or for tests nothing
void second(Op &o, Kind kind, const std::vector<int> &in, std::optional<i64> imm) {
    o.sz = kind.size;
    if (imm) {
        o.fl |= F_IMMB;
        o.imm = *imm;
    } else
        o.b = in[1];
}
// as a value, as a choice and as a jump
void comparisons(Bench &b, Kind kind, bool test, std::optional<i64> imm, bool itself = false) {
    for (u8 cc : conditions) {
        const std::string name = std::string(test ? "test " : "compare ") + conditionNames[cc] + (kind.size == 8 ? " of longs" : "") +
                                 (itself ? " with itself" : imm ? " with " + std::to_string(*imm) : "");
        auto fill = [=](Op &o, const std::vector<int> &in) {
            o.sub = cc;
            if (itself) {
                o.sz = kind.size;
                o.imm = -1;
            } else
                second(o, kind, in, imm);
        };
        b.add(name, word, [=](Code &code, int d, auto &in) { fill(code.op(test ? O_SETT : O_SET, d, in[0]), in); });
        b.add(name + " choice", word, [=](Code &code, int d, auto &in) {
            Op &o = code.op(O_SEL, d, in[0]);
            o.fl = test ? F_NEG : 0;
            o.c = in[2];
            o.e = in[3];
            o.args = 4;
            fill(o, in);
        });
        b.add(name + " jump", word, [=](Code &code, int d, auto &in) {
            const int end = code.nlab++, result = code.constant(1);
            Op &o = code.op(test ? O_BT : O_BR, -1, in[0]);
            o.lab = end;
            fill(o, in);
            code.op(O_MOVI, result).imm = 0;
            code.op(O_LABEL).lab = end;
            code.op(O_MOV, d, result);
        });
    }
}
void compares() {
    for (Kind kind : {word, wide}) {
        const auto rows = combine({list(kind), list(kind), words, words}, 120);
        for (bool test : {false, true})
            bench({kind, kind, word, word}, rows, [&](Bench &b) { comparisons(b, kind, test, {}); });
        bench({kind, kind, word, word}, combine({list(kind), list(kind), words, words}, 24), [&](Bench &b) {
            b.twins = false;
            comparisons(b, kind, true, {}, true);
            for (i64 v : {i64(0), i64(-1), i64(1), i64(4096), i64(-4096), i64(0x12345678), i64(INT32_MIN), i64(INT32_MAX)}) {
                comparisons(b, kind, false, v);
                if (v)
                    comparisons(b, kind, true, v);
            }
        });
    }
    bench({word, word, wide, wide}, combine({words, words, longs, longs}, 120), [](Bench &b) {
        b.add("choice of longs", wide, [](Code &code, int d, auto &in) {
            Op &o = code.op(O_SEL, d, in[0], in[1], in[2]);
            o.e = in[3];
            o.sub = C_L;
            o.args = 8;
        });
    });
}

void conditionFields() {
    Row fields;
    for (u64 i = 0; i < 16; ++i)
        fields.push_back(i);
    const Row summaries{0, 1, 0x7fffffff, 0x80000000, 0xffffffff};
    bench({word, word, word}, combine({words, fields, summaries}, 100), [](Bench &b) {
        b.twins = false; // a field has four bits
        for (int shift = 0; shift < 32; shift += 4)
            for (bool summary : {false, true}) {
                const std::string name = "field at " + std::to_string(shift) + (summary ? " with summary" : "");
                b.add(name, word, [=](Code &code, int d, auto &in) {
                    Op &o = code.op(O_CRI, d, in[0], in[1], summary ? in[2] : -1);
                    o.lab = shift;
                });
                for (int bits : {0, 2, 15})
                    b.add(name + " of " + std::to_string(bits), word, [=](Code &code, int d, auto &in) {
                        Op &o = code.imm(O_CRI, d, in[0], bits);
                        o.c = summary ? in[2] : -1;
                        o.lab = shift;
                    });
            }
    });
    bench({word, word, word, word}, combine({words, words, words, summaries}, 100), [](Bench &b) {
        for (int shift = 0; shift < 32; shift += 4)
            for (bool summary : {false, true})
                for (u8 sign : {0, 1}) {
                    const std::string name = "compared field at " + std::to_string(shift) + (summary ? " with summary" : "") +
                                             (sign ? " signed" : "");
                    b.add(name, word, [=](Code &code, int d, auto &in) {
                        Op &o = code.op(O_CRT, d, in[0], in[1], in[2]);
                        o.e = summary ? in[3] : -1;
                        o.sub = sign;
                        o.lab = shift;
                    });
                    if (shift % 8)
                        continue;
                    for (i64 v : {0, 1, -1, 4096, 0x12345678, INT32_MIN})
                        b.add(name + " with " + std::to_string(v), word, [=](Code &code, int d, auto &in) {
                            Op &o = code.imm(O_CRT, d, in[0], v);
                            o.b = in[1];
                            o.e = summary ? in[3] : -1;
                            o.sub = sign;
                            o.lab = shift;
                        });
                }
    });
}

// ---- floats, as bits
const Row singles{0,          0x80000000, 0x3f800000, 0xbf800000, 0x3fc00000, 0x40400000, 0x3f800001, 0x3effffff, 0x00800000,
                  0x80800000, 0x00800001, 0x01000000, 0x00000001, 0x80000001, 0x007fffff, 0x00400000, 0x7f7fffff, 0xff7fffff,
                  0x7f800000, 0xff800000, 0x7fc00000, 0xffc12345, 0x7f812345, 0xff800001, 0x4b800000, 0x33800000, 0x20000000,
                  0x1f800000, 0x1f7fffff, 0xc2f6e979};
const Row doubles{0,
                  0x8000000000000000,
                  0x3ff0000000000000,
                  0xbff8000000000000,
                  0x4008000000000000,
                  0x3ff0000000000001,
                  0x3ff0000010000000, // halfway between two singles
                  0x3ff0000030000000,
                  0x3ff0000008000000, // and between two multipliers
                  0x3ff0000018000000,
                  0x3ff0000017ffffff,
                  0x3810000000000000, // the smallest normal single and its neighbours
                  0x380fffffffffffff,
                  0xb80fffffe0000000,
                  0x380fffffc0000000,
                  0x3800000000000000,
                  0x36a0000000000000, // the smallest single
                  0x36a8000000000000,
                  0xb690000000000000,
                  0x47efffffe0000000, // the largest one
                  0x47effffff0000000,
                  0x7fefffffffffffff,
                  0x0010000000000000,
                  0x0010000000000001,
                  0x000fffffffffffff,
                  0x8000000000000001,
                  0x0000000012345678,
                  0x2000000000000000, // products of these two are too small
                  0x1ff0000000000000,
                  0x1fffffffffffffff,
                  0x7ff0000000000000,
                  0xfff0000000000000,
                  0x7ff8000000000000,
                  0xfff8000012345678,
                  0x7ff4000000000000,
                  0xfff0000020000000,
                  0x7ff0000000000001}; // nothing of it fits in a single
Row pairList() {
    Row result;
    std::mt19937 random(11);
    for (u64 x : singles)
        for (int i = 0; i < 3; ++i)
            result.push_back(x << 32 | singles[random() % singles.size()]);
    return result;
}
const Row pairValues = pairList();

Emit floatOp(u8 code, u8 sub, u8 size, u8 flags) {
    return [=](Code &program, int d, const std::vector<int> &in) {
        Op &o = program.op(code, d, in[0], in.size() > 1 ? in[1] : -1, in.size() > 2 ? in[2] : -1);
        o.sub = sub;
        o.sz = size;
        o.fl = flags;
    };
}

void floatArithmetic() {
    static constexpr const char *names[] = {"add", "subtract", "multiply", "divide"};
    bench({real4, real4}, combine({singles, singles}, 999), [](Bench &b) {
        for (u8 sub = 0; sub < 4; ++sub) {
            b.add(std::string("single ") + names[sub], real4, floatOp(O_FBIN, sub, 4, 0));
            b.add(std::string("plain single ") + names[sub], real4, floatOp(O_FBIN, sub, 4, F_PURE));
        }
    });
    bench({real8, real8}, combine({doubles, doubles}, 1500), [](Bench &b) {
        for (u8 sub = 0; sub < 4; ++sub) {
            b.add(std::string("double ") + names[sub], real8, floatOp(O_FBIN, sub, 8, 0));
            b.add(std::string("plain double ") + names[sub], real8, floatOp(O_FBIN, sub, 8, F_PURE));
            b.add(std::string("rounded ") + names[sub], real4, floatOp(O_FBIN, sub, 8, F_MIN));
        }
    });
    bench({real8, real8}, combine({pairValues, pairValues}, 1000), [](Bench &b) {
        for (u8 sub = 0; sub < 4; ++sub)
            b.add(std::string("pair ") + names[sub], real8, floatOp(O_PBIN, sub, 8, 0));
    });
}

// sums that end between two singles, or cancel
std::vector<Row> closeSums(int count) {
    std::mt19937_64 random(13);
    std::vector<Row> rows;
    for (int i = 0; i < count; ++i) {
        u64 a = 0, c = 0, b = 0;
        for (int lane : {0, 32}) {
            const u32 x = 0x3f800000 | (u32(random()) & 0x7fffff), y = 0x3f800000 | (u32(random()) & 0x7fffff);
            const u32 product = u32(guest::singles(guest::Multiply, x, y));
            const u32 z = (product + (u32(random() % 50) - 25) * 0x800000) ^ u32(random()) << 31;
            a |= u64(x) << lane;
            c |= u64(y) << lane;
            b |= u64(z) << lane;
        }
        rows.push_back({a, c, b});
    }
    return rows;
}
void fusedArithmetic() {
    auto with = [](std::vector<Row> rows, const std::vector<Row> &more) {
        rows.insert(rows.end(), more.begin(), more.end());
        return rows;
    };
    bench({real4, real4, real4}, with(combine({singles, singles, singles}, 4000), closeSums(500)), [](Bench &b) {
        for (u8 form = 0; form < 4; ++form)
            b.add("fused " + std::to_string(form), real4, floatOp(O_FMAS, 0, 4, u8((form & 1 ? F_SUBT : 0) | (form & 2 ? F_NEG : 0))));
    });
    // flushed inputs hide behind a result of the smallest normal number
    std::vector<Row> hidden;
    for (u64 b : {0x00800000ull, 0x80800000ull})
        for (u64 a : {0x00000001ull, 0x80000001ull, 0x007fffffull})
            hidden.push_back({a << 32 | 0x3f800000, 0x4b8000003f800000, b << 32 | 0x3f800000});
    bench({real8, real8, real8}, with(with(combine({pairValues, pairValues, pairValues}, 3000), closeSums(500)), hidden), [](Bench &b) {
        b.add("fused pair", real8, floatOp(O_PFMA, 0, 8, 0));
        b.add("fused pair, subtracting", real8, floatOp(O_PFMA, 0, 8, F_SUBT));
    });
}

void floatMoves() {
    auto single = [](u8 code, u8 size) { return floatOp(code, 0, size, 0); };
    bench({real4}, combine({singles}, 999), [&](Bench &b) {
        b.add("move", real4, single(O_FMOV, 4));
        b.add("negate", real4, single(O_FNEG, 4));
        b.add("absolute", real4, single(O_FABS, 4));
        b.add("bits", word, single(O_MOVR, 4));
        b.add("zero", real4, [](Code &code, int d, auto &) { code.op(O_FZERO, d); });
        b.add("convert", real8, single(O_SS2SD, 4));
        b.add("widen", real8, single(O_WIDEN, 4));
        b.add("widen a result", real8, [](Code &code, int d, auto &in) { // never subnormal, nans stay as they are
            const int x = code.real(4);
            code.op(O_FBIN, x, in[0], in[0]);
            code.op(O_WIDEN, d, x);
        });
    });
    bench({real8}, combine({doubles}, 999), [&](Bench &b) {
        b.add("move", real8, single(O_FMOV, 8));
        b.add("negate", real8, single(O_FNEG, 8));
        b.add("absolute", real8, single(O_FABS, 8));
        b.add("bits", wide, single(O_MOVR, 8));
        b.add("zero", real8, [](Code &code, int d, auto &) { code.op(O_FZERO, d).sz = 8; });
        b.add("convert", real4, single(O_SD2SS, 8));
        b.add("round", real4, single(O_FORCES, 8));
        b.add("round to 25 bits", real8, single(O_F25, 8));
        b.add("single bits", word, single(O_CVS, 8));
        b.add("narrow", real4, single(O_NARROW, 8));
        b.add("narrow and widen", real8, [](Code &code, int d, auto &in) {
            const int x = code.real(4);
            code.op(O_NARROW, x, in[0]).sz = 8;
            code.op(O_WIDEN, d, x);
        });
    });
    bench({real8}, combine({pairValues}, 999), [&](Bench &b) {
        b.add("pair negate", real8, single(O_PNEG, 8));
        b.add("pair absolute", real8, single(O_PABS, 8));
        b.add("first", real4, single(O_GETPS0, 8));
        b.add("first twice", real8, single(O_BC0, 8));
        b.add("second twice", real8, single(O_BC1, 8));
        b.add("single of a pair", real4, [](Code &code, int d, auto &in) { // subnormals in it still count
            const int x = code.real(4), y = code.real();
            code.op(O_PNEG, y, in[0]).sz = 8;
            code.op(O_GETPS0, x, y).sz = 8;
            code.op(O_FBIN, d, x, x).sub = 0;
        });
    });
    bench({word, word}, combine({words, words}, 99), [&](Bench &b) {
        b.add("float of bits", real4, [](Code &code, int d, auto &in) { code.op(O_MOVD, d, in[0]); });
        b.add("pair of words", real8, floatOp(O_PACKI, 0, 8, 0));
    });
    bench({wide}, combine({longs}, 99), [&](Bench &b) { b.add("double of bits", real8, single(O_MOVD, 8)); });
    bench({real4, real4}, combine({singles, singles}, 99), [&](Bench &b) { b.add("pack", real8, single(O_PACK, 8)); });
    bench({real8, real8}, combine({pairValues, pairValues}, 99), [&](Bench &b) {
        for (u8 sub = 0; sub < 4; ++sub)
            b.add("merge " + std::to_string(sub), real8, floatOp(O_MERGE, sub, 8, 0));
    });
}

void floatCompares() {
    for (Kind kind : {real4, real8}) {
        const Row &numbers = kind == real4 ? singles : doubles;
        static constexpr u8 codes[] = {C_A, C_AE, C_B, C_BE, C_FEQ, C_FNE, C_P, C_P ^ 1};
        bench({kind, kind, word}, combine({numbers, numbers, words}, 1500), [&](Bench &b) {
            for (u8 cc : codes) {
                b.add(std::string("float ") + conditionNames[cc], word, [=](Code &code, int d, auto &in) {
                    Op &o = code.op(O_SETF, d, in[0], in[1]);
                    o.sub = cc;
                    o.sz = kind.size;
                });
                b.add(std::string("float jump ") + conditionNames[cc], word, [=](Code &code, int d, auto &in) {
                    const int end = code.nlab++, result = code.constant(1);
                    Op &o = code.op(O_BRF, -1, in[0], in[1]);
                    o.sub = cc;
                    o.sz = kind.size;
                    o.lab = end;
                    code.op(O_MOVI, result).imm = 0;
                    code.op(O_LABEL).lab = end;
                    code.op(O_MOV, d, result);
                });
            }
            for (int shift = 0; shift < 32; shift += 4)
                b.add("float field at " + std::to_string(shift), word, [=](Code &code, int d, auto &in) {
                    Op &o = code.op(O_CRF, d, in[2], in[0], in[1]);
                    o.sz = kind.size;
                    o.lab = shift;
                });
        });
    }
}

// the helpers are only for what the processor gets wrong
void ordinaryNumbersStayInline() {
    Code code;
    const int x = loadAt(code, real4, inAt), y = loadAt(code, real4, inAt + 8);
    const int p = loadAt(code, real8, inAt + 16), q = loadAt(code, real8, inAt + 24);
    const int r = loadAt(code, real8, inAt + 32), s = loadAt(code, real8, inAt + 40);
    int next = 0;
    auto add = [&](u8 op, u8 sub, u8 size, u8 flags, Kind out, std::vector<int> in) {
        const int d = code.value(out.fp, out.size);
        floatOp(op, sub, size, flags)(code, d, in);
        storeAt(code, d, outAt + 8 * next++);
    };
    for (u8 sub = 0; sub < 4; ++sub) {
        add(O_FBIN, sub, 4, 0, real4, {x, y});
        add(O_FBIN, sub, 8, 0, real8, {p, q});
        add(O_FBIN, sub, 8, F_MIN, real4, {p, q});
        add(O_PBIN, sub, 8, 0, real8, {r, s});
        add(O_FMAS, 0, 4, u8(sub & 1 ? F_SUBT : 0) | u8(sub & 2 ? F_NEG : 0), real4, {x, y, x});
    }
    add(O_PFMA, 0, 8, 0, real8, {r, s, s});
    add(O_PFMA, 0, 8, F_SUBT, real8, {r, s, s});
    add(O_WIDEN, 0, 4, 0, real8, {x});
    add(O_F25, 0, 8, 0, real8, {p});
    add(O_CVS, 0, 8, 0, word, {p});
    add(O_NARROW, 0, 8, 0, real4, {p});
    code.finish();
    const Program program(code);
    State start = randomState(1);
    const Row numbers[] = {
        {0x3fc00000, 0x40400000, 0x3ff8000000000000, 0x4008000000000000, 0x3fc0000040400000, 0x40a00000bf800000},
        {0xc2f6e979, 0x3dcccccd, 0xc05edd2f1a9fbe77, 0x3fb999999999999a, 0xc2f6e9793dcccccd, 0x3dcccccdc2f6e979},
        {0, 0x3f800000, 0, 0x3ff0000000000000, 0, 0x3f8000003f800000}}; // zeros are common too
    for (const Row &row : numbers) {
        std::copy(row.begin(), row.end(), start.in);
        exactCalls = 0;
        program.compare(start);
        check(!exactCalls, std::to_string(exactCalls) + " helper calls for ordinary numbers");
    }
}

// ---- guest memory
Row around(u32 address, int before, int after) {
    Row result;
    for (int i = -before; i < after; ++i)
        result.push_back(u32(address + u32(i)));
    return result;
}
Row join(std::initializer_list<Row> lists) {
    Row result;
    for (const Row &one : lists)
        result.insert(result.end(), one.begin(), one.end());
    return result;
}
// plain addresses, every way over the end of a page, a page that can only be read and a device
const Row flatPlaces = join({around(ram, 0, 9), around(0x80100000, 9, 5), {0x80100000 - 32, 0, 5, 0xffffffe0, 0xffffffe1}});
const Row places = join({flatPlaces,
                         around(0x90100000, 9, 5),
                         {0x90100000 - 32, 0x90100000 - 31, 0x90100000 - 16, 0x90100000 - 15, 0x80200010, 0x80200011, 0x801ffffc,
                          0x801ffffe, 0xcc008000, 0xcc008001, 0xcc008003, 0xcc008004}});

// the place is the input plus the displacement, which can wrap
template <class G> void everyDisplacement(Bench &b, const std::string &name, std::optional<Kind> out, G access) {
    for (i64 disp : {0, 4, -4, 0x7ffc, -0x8000, 0x12345678})
        b.add(name + " at " + std::to_string(disp), out, [=](Code &code, int d, auto &in) {
            int base = in[0];
            if (disp) {
                base = code.reg();
                code.imm(O_ALU, base, in[0], disp).sub = A_SUB;
            }
            access(code, d, base, disp, in);
        });
}
// and the same without a register
template <class G> void everyFixedPlace(const std::vector<Kind> &kinds, const Row &values, const std::string &name, std::optional<Kind> out, G access) {
    bench(kinds, combine({{0}, values}, 20), [&](Bench &b) {
        b.alone = !out;
        b.twins = false;
        for (u64 at : places)
            b.add(name + " at fixed " + hex(at), out, [=](Code &code, int d, auto &in) { access(code, d, -1, i64(at), in); });
    });
}

constexpr Kind accessKinds[] = {word, wide, real4, real8};
bool fits(Kind kind, u8 size) { return kind.fp || kind.size == 8 ? kind.size == size : size <= 4; }

void loads() {
    for (Kind kind : accessKinds)
        for (u8 size : {1, 2, 4, 8}) {
            if (!fits(kind, size))
                continue;
            const std::string name = std::string(kind.fp ? "float" : "int") + " load of " + std::to_string(size);
            for (u8 op : {O_LDG, O_LDP}) {
                auto access = [=](Code &code, int d, int base, i64 disp, auto &) {
                    Op &o = code.op(op, d, base);
                    o.imm = disp;
                    o.sz = size;
                };
                if (op == O_LDG) {
                    bench({word}, combine({places}, 999), [&](Bench &b) { everyDisplacement(b, name, kind, access); });
                    everyFixedPlace({word, word}, {0}, name, kind, access);
                } else // through a resolved range, its low half is the guest address
                    bench({word}, combine({places}, 999), [&](Bench &b) {
                        b.add(name + " through a pointer", kind, [=](Code &code, int d, auto &in) {
                            const int pointer = code.reg(8);
                            Op &o = code.op(O_RANGE, pointer, in[0]);
                            o.imm = -8;
                            o.sz = 8;
                            access(code, d, pointer, 8, in);
                        });
                    });
            }
        }
}

void stores() {
    for (Kind kind : accessKinds)
        for (u8 size : {1, 2, 4, 8}) {
            if (!fits(kind, size))
                continue;
            const Row values = kind.size == 8 ? Row{0x0123456789abcdef, 0xfedcba9876543210} : Row{0x89abcdef, 0x01234567};
            for (u8 flags : {u8(F_CHK), u8(0)}) {
                const std::string name = std::string(flags ? "" : "unchecked ") + (kind.fp ? "float" : "int") + " store of " + std::to_string(size);
                auto access = [=](Code &code, int, int base, i64 disp, auto &in) { code.store(base, disp, in[1], size, flags); };
                bench({word, kind}, combine({flags ? places : flatPlaces, values}, 999), [&](Bench &b) {
                    b.alone = true;
                    everyDisplacement(b, name, {}, access);
                });
                if (flags)
                    everyFixedPlace({word, kind}, values, name, {}, access);
            }
            // a pointer is a guest address here, null or not and proven or not
            bench({word, kind}, combine({places, values}, 999), [&](Bench &b) {
                b.alone = true;
                for (u8 flags : {u8(F_HOST), u8(F_HOST | F_PURE)}) {
                    b.add("store through a pointer", {}, [=](Code &code, int, auto &in) {
                        const int pointer = code.reg(8);
                        Op &range = code.op(O_RANGE, pointer, in[0]);
                        range.imm = -8;
                        range.sz = 8;
                        Op &o = code.store(in[0], 0, in[1], size, flags);
                        o.c = pointer;
                        o.args = 8;
                    });
                    b.add("store without a pointer", {}, [=](Code &code, int, auto &in) { code.store(in[0], 4, in[1], size, flags); });
                }
            });
        }
    bench({word}, combine({places}, 999), [](Bench &b) {
        b.alone = true;
        for (u8 size : {1, 2, 4})
            for (u32 v : {0u, 0xffffffffu, 0x12345678u, 0x80u})
                for (u8 flags : {u8(F_CHK), u8(F_HOST)})
                    b.add("store of " + hex(v), {}, [=](Code &code, int, auto &in) { code.storeImm(in[0], 4, v, size, flags); });
    });
    bench({word}, combine({flatPlaces}, 999), [](Bench &b) {
        b.alone = true;
        for (u8 size : {1, 2, 4})
            b.add("unchecked constant", {}, [=](Code &code, int, auto &in) { code.storeImm(in[0], 0, 0x12345678, size, 0); });
    });
}

// a value that only goes from one place to another is never swapped
void copies() {
    for (bool spilled : {false, true})
        for (Kind kind : accessKinds)
            for (u8 size : {2, 4, 8}) {
                if (!fits(kind, size))
                    continue;
                Code code;
                Pressure pressure(code, spilled);
                const int from = loadAt(code, word, inAt), to = loadAt(code, word, inAt + 8), v = code.value(kind.fp, kind.size);
                code.load(v, from, 0, size);
                code.store(to, 0, v, size);
                pressure.release();
                code.finish();
                const Program program(code);
                check(program.made().raw.at(size_t(v)), "a copy was swapped");
                State start = randomState(size);
                for (const Row &row : combine({places, places}, 300)) {
                    std::copy(row.begin(), row.end(), start.in);
                    program.compare(start);
                }
            }
}

// two words in one access, and blocks of saved registers that are also values
void wordAccess(int count, bool loads, i64 disp, std::optional<u64> fixed, bool spilled) {
    Code code;
    Pressure pressure(code, spilled);
    const int base = loadAt(code, word, inAt);
    std::vector<int> list;
    for (int i = 0; i < count; ++i) {
        list.push_back(code.reg());
        if (!loads) { // not what the context has
            const int old = loadAt(code, word, outAt + i * 4);
            code.imm(O_ALU, list.back(), old, 5).sub = A_XOR;
        }
    }
    if (loads && disp)
        list.back() = base;
    Op &o = code.list(loads ? O_LDW : O_STW, -1, "", list);
    o.a = fixed ? -1 : base;
    o.imm = fixed ? i64(*fixed) : disp;
    o.sz = u8(count * 4);
    for (int i = 0; i < count; ++i) // backwards, neighbours would go to the context in one piece
        storeAt(code, list[size_t(i)], outAt + 64 + (count - 1 - i) * 4);
    storeAt(code, base, outAt + 128);
    pressure.release();
    code.finish();
    const Program program(code);
    State start = randomState(u32(count));
    for (u64 address : fixed ? Row{0} : places) {
        start.in[0] = address;
        try {
            program.compare(start);
        } catch (const std::exception &error) {
            throw std::runtime_error(std::to_string(count) + (loads ? " words from " : " words to ") +
                                     hex(fixed ? *fixed : address + u64(disp)) + ": " + error.what());
        }
    }
}
void wordAccesses() {
    for (int count : {2, 4, 8})
        for (bool loads : {true, false})
            for (bool spilled : {false, true}) {
                wordAccess(count, loads, 0, {}, spilled);
                wordAccess(count, loads, 8, {}, spilled);
                for (u64 at : places)
                    wordAccess(count, loads, 0, at, spilled);
            }
}

// registers that only move between the context and memory take the direct way
void savedRegisters() {
    for (int count : {4, 8})
        for (bool loads : {true, false})
            for (bool spilled : {false, true}) {
                Code code;
                Pressure pressure(code, spilled);
                const int base = loadAt(code, word, inAt);
                std::vector<int> list;
                auto move = [&](bool load) {
                    for (int i = 0; i < count; ++i)
                        if (load)
                            list.push_back(code.gpr(24 + i));
                        else
                            code.gpr(24 + i, list[size_t(i)]);
                };
                if (loads)
                    for (int i = 0; i < count; ++i)
                        list.push_back(code.reg());
                else
                    move(true);
                Op &o = code.list(loads ? O_LDW : O_STW, -1, "", list);
                o.a = base;
                o.sz = u8(count * 4);
                if (loads)
                    move(false);
                storeAt(code, base, outAt);
                pressure.release();
                code.finish();
                const Program program(code);
                const auto &ops = program.made().made.ops;
                check(std::any_of(ops.begin(), ops.end(),
                                  [](const Op &op) { return (op.code == O_LDW || op.code == O_STW) && op.fl & F_CTX; }),
                      "saved registers went through values");
                State start = randomState(u32(count));
                for (u64 address : places) {
                    start.in[0] = address;
                    program.compare(start);
                }
            }
}

void pairAccesses() {
    auto access = [](u8 op) {
        return [=](Code &code, int d, int base, i64 disp, auto &in) {
            Op &o = code.op(op, d, base, op == O_LDPAIR ? -1 : in[1]);
            o.imm = disp;
            o.sz = 8;
            o.fl = F_CHK;
        };
    };
    bench({word}, combine({places}, 999), [&](Bench &b) { everyDisplacement(b, "pair load", real8, access(O_LDPAIR)); });
    everyFixedPlace({word, word}, {0}, "pair load", real8, access(O_LDPAIR));
    for (u8 op : {O_STPAIR, O_STSCP}) {
        const Row &values = op == O_STPAIR ? pairValues : doubles;
        const std::string name = op == O_STPAIR ? "pair store" : "store of a scalar as a pair";
        bench({word, real8}, combine({places, values}, 600), [&](Bench &b) {
            b.alone = true;
            everyDisplacement(b, name, {}, access(op));
        });
        bench({word, real8}, combine({{ram, 0xcc008000}, values}, 999), [&](Bench &b) { // every value, both ways
            b.alone = true;
            b.add(name, {}, [=](Code &code, int d, auto &in) { access(op)(code, d, in[0], 0, in); });
        });
        everyFixedPlace({word, real8}, values, name, {}, access(op));
    }
}

// what the runtime is asked for has to leave everything except the scratch registers alone
void wrappersKeepRegisters() {
#define CASE(name) {"fgs_" #name, &fgs_##name},
    const std::pair<const char *, void (*)()> all[] = {WRAPPERS(CASE)};
    for (auto [name, function] : all) {
        Registered registers;
        registers.call(reinterpret_cast<const void *>(function));
        registers.keeps(0x1ff8f1ff, ~0xfull & 0xffffffff, name);
    }
    events.clear();
    Registered registers; // where the values go
    registers.in.x[9] = 0x1cc008000;
    registers.in.x[10] = 0x0123456789abcdef;
    registers.call(reinterpret_cast<const void *>(&fgs_m64));
    registers.call(reinterpret_cast<const void *>(&fgs_m16));
    const std::vector<Event> wanted{{"m64", 0xcc008000, 0x0123456789abcdef}, {"m16", 0xcc008000, 0xcdef}};
    check(events == wanted, "wrapper arguments" + describe(events));
}

// ---- calls
void helperCalls() {
    // in the order of crowd
    const Kind types[] = {word, real8, wide, real4, word, word, real8, wide, real4, word, real8,
                          word, wide,  real8, word, real4, real8, real4, wide, real8, word, real4};
    for (bool spilled : {false, true}) {
        Code code;
        Pressure pressure(code, spilled);
        std::vector<int> arguments;
        for (int i = int(std::size(types)) - 1; i >= 0; --i) // backwards, so most of them are in each other's place
            arguments.insert(arguments.begin(), loadAt(code, types[i], outAt + i * 8));
        const int d = code.real(), e = code.real(4), f = code.reg(), g = code.reg();
        code.list(O_HCALL, d, "crowd", arguments);
        code.list(O_WCALL, e, "half", {arguments[1]});
        code.list(O_HCALL, f, "mix", {arguments[0], arguments[4], arguments[5]});
        Op &shift = code.op(O_SHV, g, f, code.constant(4)); // sees more than the low half
        shift.sub = S_SHR;
        shift.fl = F_CHK;
        storeAt(code, d, inAt);
        storeAt(code, e, inAt + 8);
        storeAt(code, f, inAt + 16);
        storeAt(code, g, inAt + 24);
        for (size_t i = 0; spilled && i < arguments.size(); ++i) // otherwise most are in registers and end there
            storeAt(code, arguments[i], outAt + 200 * 8 + int(i) * 8);
        pressure.release();
        code.finish();
        const Emitted emitted = emit({code});
        State state = randomState(9);
        const State start = state;
        Image(emitted.object).call("f", &state);
        const u64 *x = start.out;
        auto real = [&](int i) { return value<double>(x[i]); };
        auto single = [&](int i) { return value<float>(u32(x[i])); };
        const double wanted = crowd(u32(x[0]), real(1), x[2], single(3), u32(x[4]), u32(x[5]), real(6), x[7], single(8), u32(x[9]),
                                    real(10), u32(x[11]), x[12], real(13), u32(x[14]), single(15), real(16), single(17), x[18],
                                    real(19), u32(x[20]), single(21));
        check(state.in[0] == raw(wanted), "arguments of a helper");
        check(u32(state.in[1]) == raw(0.5f), "single result");
        const u32 mixed = u32(mix(u32(x[0]), u32(x[4]), u32(x[5])));
        check(u32(state.in[2]) == mixed && u32(state.in[3]) == mixed >> 4, "word result");
        for (size_t i = 0; spilled && i < std::size(types); ++i) {
            const u64 mask = types[i].size == 8 ? ~0ull : 0xffffffff;
            check(!((state.out[200 + i] ^ x[i]) & mask), "argument " + std::to_string(i) + " after the call");
        }
        check(!std::memcmp(&state.context, &start.context, sizeof start.context), "registers after a call");
    }
}

// both conventions for what goes on the stack, whatever this machine uses itself
void stackArguments() {
    const bool mac = g_macos;
    for (bool macos : {false, true})
        for (bool spilled : {false, true}) {
            Code code;
            Pressure pressure(code, spilled);
            std::vector<int> list;
            for (int i = 0; i < 8; ++i) {
                list.push_back(loadAt(code, wide, outAt + i * 8));
                list.push_back(loadAt(code, real8, outAt + (8 + i) * 8));
            }
            list.push_back(loadAt(code, word, outAt + 16 * 8));
            list.push_back(loadAt(code, real4, outAt + 17 * 8));
            list.push_back(loadAt(code, real4, outAt + 18 * 8));
            list.push_back(loadAt(code, wide, outAt + 19 * 8));
            code.list(O_HCALL, -1, "record", list);
            pressure.release();
            code.finish();
            g_macos = macos;
            const Emitted emitted = emit({code});
            g_macos = mac;
            State state = randomState(21);
            const u64 *x = state.out;
            const u64 a = u32(x[16]), b = u32(x[17]), c = u32(x[18]);
            Image(emitted.object).call("f", &state);
            for (int i = 0; i < 16; ++i)
                check(recorded[i] == x[i], "register argument " + std::to_string(i));
            const u64 *stack = recorded + 16;
            if (macos)
                check(stack[0] == (a | b << 32) && u32(stack[1]) == c && stack[2] == x[19], "packed arguments");
            else
                check(u32(stack[0]) == a && u32(stack[1]) == b && u32(stack[2]) == c && stack[3] == x[19], "stack arguments");
        }
}

// plain arguments on both sides, more than there are registers for, and three results
void stateFreeCalls() {
    constexpr int count = 12;
    for (bool spilled : {false, true})
        for (bool calls : {false, true}) { // in the callee, its parameters live across that
            Code caller, callee("g");
            callee.stateFree = true;
            std::vector<int> parameters, arguments;
            auto type = [](int i) { return i == 3 || i == 10 ? wide : word; };
            for (int i = 0; i < count; ++i) {
                parameters.push_back(callee.value(false, type(i).size));
                callee.op(O_PARAM, parameters.back()).imm = i;
            }
            int extra = callee.constant(0);
            if (calls) {
                extra = callee.reg();
                callee.list(O_HCALL, extra, "mix", {parameters[8], parameters[0], parameters[9]});
            }
            int sum = extra;
            for (int i = 0; i < count; ++i) {
                if (i == 5 || type(i) == wide) // one of them is not used
                    continue;
                const int part = callee.reg(), next = callee.reg();
                callee.imm(O_IMUL, part, parameters[size_t(i)], i + 1);
                callee.op(O_ALU, next, sum, part).sub = A_ADD;
                sum = next;
            }
            const int both = callee.reg(8);
            Op &x = callee.op(O_ALU, both, parameters[3], parameters[10]);
            x.sub = A_XOR;
            x.sz = 8;
            callee.op(O_RET, -1, sum, both, parameters[11]);
            callee.warmEnd = int(callee.ops.size());

            Pressure pressure(caller, spilled);
            for (int i = count - 1; i >= 0; --i)
                arguments.insert(arguments.begin(), loadAt(caller, type(i), outAt + i * 8));
            const int a = caller.reg(), b = caller.reg(8), c = caller.reg();
            caller.list(O_CALLS, a, "g", arguments);
            caller.op(O_RES, b).sub = 1;
            caller.op(O_RES, c).sub = 2;
            storeAt(caller, a, inAt);
            storeAt(caller, b, inAt + 8);
            storeAt(caller, c, inAt + 16);
            pressure.release();
            caller.finish();
            const Emitted emitted = emit({caller, callee});
            const auto definitions = emitted.object.definitions();
            check(definitions[emitted.object.ix.at("g_fast")] >= 0 && !emitted.object.ix.count("g"), "entry of a state-free function");
            State state = randomState(33);
            const State start = state;
            Image(emitted.object).call("f", &state);
            const u64 *v = start.out;
            u32 wanted = calls ? u32(mix(u32(v[8]), u32(v[0]), u32(v[9]))) : 0;
            for (int i = 0; i < count; ++i)
                if (i != 5 && type(i) == word)
                    wanted += u32(v[i]) * u32(i + 1);
            check(u32(state.in[0]) == wanted, "first result");
            check(state.in[1] == (v[3] ^ v[10]), "second result");
            check(u32(state.in[2]) == u32(v[11]), "third result");
            check(!std::memcmp(&state.context, &start.context, sizeof start.context), "registers after a state-free call");
        }
}

int countCalls(const Obj &o, const ArmFrame &frame, const std::string &symbol, bool jumps) {
    int found = 0;
    for (const Reloc &r : o.rt)
        if (r.off >= frame.begin && r.off < frame.end && r.sym < SYM_CONST && o.names[r.sym] == symbol)
            found += object_value<u32>(o.text, r.off) == (jumps ? 0x14000000u : 0x94000000u);
    return found;
}

void tailCalls() {
    for (bool pressed : {false, true}) {
        Code f, g("g"), h("h"), k("k");
        Pressure pressure(f, pressed);
        pressure.release();
        f.list(O_CALLG, -1, "g", {});
        f.finish();
        // g hands its values to h, h turns them around for k and k's results are those of h
        const int a = g.gpr(24), b = g.gpr(25), c = g.gpr(26), d = g.reg(), e = g.reg();
        g.list(O_CALLS, d, "h", {a, b, c});
        g.op(O_RES, e).sub = 1;
        g.gpr(27, d);
        g.gpr(28, e);
        g.finish();
        h.stateFree = k.stateFree = true;
        std::vector<int> x, y;
        for (Code *code : {&h, &k})
            for (int i = 0; i < 3; ++i) {
                const int p = code->reg();
                code->op(O_PARAM, p).imm = i;
                (code == &h ? x : y).push_back(p);
            }
        h.list(O_CALLS, -1, "k", {x[2], x[0], x[1]});
        h.finish();
        const int difference = k.reg();
        k.op(O_ALU, difference, y[0], y[1]).sub = A_SUB;
        k.op(O_RET, -1, difference, y[2]);
        k.warmEnd = int(k.ops.size());
        const Emitted emitted = emit({f, g, h, k});
        const Obj &o = emitted.object;
        check(countCalls(o, o.frames[0], "g_fast", true) == 1 && countCalls(o, o.frames[2], "k_fast", true) == 1, "tail call");
        check(countCalls(o, o.frames[1], "h_fast", false) == 1, "call");
        check(o.frames[0].linked == pressed && !o.frames[2].linked && !o.frames[2].size, "frame of a function that only jumps");
        State state = randomState(3);
        const State start = state;
        Image(o).call("f", &state);
        const u32 *v = start.context.gpr;
        check(state.context.gpr[27] == v[26] - v[24] && state.context.gpr[28] == v[25], "results through a tail call");
    }
}

// the guarded registers come back, and every call in between is in a region the unwinder finds
void guards() {
    constexpr u32 outer = 1u << 14 | 1u << 31, inner = 1u << 20;
    for (bool spilled : {false, true}) {
        Code code, callee("g");
        callee.list(O_HCALL, -1, "changeFprs", {-2});
        callee.finish();
        code.arrBytes = 40;
        Pressure pressure(code, spilled);
        const int at = loadAt(code, word, inAt), v = code.reg();
        auto guard = [&](u8 op, u32 mask, int place) {
            Op &o = code.op(op);
            o.imm = mask;
            o.args = place;
        };
        guard(O_GUARD, outer, 8);
        code.load(v, at, 0, 4); // its slow path is far away from here
        guard(O_GUARD, inner, 32);
        code.list(O_CALLG, -1, "g", {});
        guard(O_UNGUARD, inner, 32);
        storeAt(code, code.fpr(20), outAt + 8);
        code.list(O_CALLG, -1, "g", {});
        guard(O_UNGUARD, outer, 8);
        storeAt(code, v, outAt);
        for (size_t i = 0; i < pressure.ints.size(); ++i) // not the floats, the test looks at those of the context
            code.gpr(int(i), pressure.ints[i]);
        code.finish();
        const Emitted emitted = emit({code, callee});
        const Obj &o = emitted.object;
        State state = randomState(4);
        const State start = state;
        state.in[0] = 0xcc008000;
        events.clear();
        Image(o).call("f", &state);
        for (int i = 0; i < 32; ++i) {
            const bool kept = outer >> i & 1;
            check(raw(state.context.fpr[i]) == (kept ? raw(start.context.fpr[i]) : raw(-1.5)), "guarded fpr " + std::to_string(i));
        }
        check(state.out[1] == raw(start.context.fpr[20]), "fpr of the inner guard");
        check(!std::memcmp(state.context.gpr, start.context.gpr, sizeof start.context.gpr), "registers after guards");
        check(events.size() == 1 && u32(state.out[0]) == u32(events[0].value), "load under a guard");

        const ArmFrame &frame = o.frames[0];
        check(!o.guards(0).empty() && frame.linked, "guard table");
        int calls = 0;
        for (const Reloc &r : o.rt) {
            if (r.type != BRANCH26 || r.off < frame.begin || r.off >= frame.end)
                continue;
            const u32 place = r.off - frame.begin;
            std::vector<std::pair<u32, u32>> around; // innermost first
            for (const GuardRegion &region : frame.guards)
                if (place >= region.begin && place < region.end)
                    around.push_back({region.mask, region.offset});
            std::vector<std::pair<u32, u32>> wanted;
            if (o.names[r.sym] == "g_fast" && !calls++)
                wanted.push_back({inner, 32});
            wanted.push_back({outer, 8});
            check(around == wanted, "guards around a call of " + o.names[r.sym]);
        }
        check(calls == 2, "guarded calls");
    }
}
// a call at the very end still has to come back for the guard
void noTailCallUnderAGuard() {
    Code code, callee("g");
    callee.finish();
    code.arrBytes = 8;
    Op &guard = code.op(O_GUARD);
    guard.imm = 1 << 14;
    code.list(O_CALLG, -1, "g", {});
    Op &end = code.op(O_UNGUARD);
    end.imm = 1 << 14;
    code.finish();
    const Emitted emitted = emit({code, callee});
    check(countCalls(emitted.object, emitted.object.frames[0], "g_fast", false) == 1, "guarded call");
}

// the body gets a frame of the runtime that lives longer than its own
void setjmpEntry() {
    Code caller("caller"), code;
    code.jump = true;
    const int frame = code.reg(8), function = code.reg(8), seen = code.reg(), next = code.reg();
    code.op(O_PARAM, frame);
    const int count = code.gpr(0);
    Op &address = code.op(O_SYM, function);
    address.imm = code.sym("mix");
    address.sz = 8;
    code.list(O_HCALL, seen, "indirect", {function, frame, count});
    code.imm(O_ALU, next, count, 1).sub = A_ADD;
    code.gpr(0, next);
    code.gpr(1, seen);
    code.finish();
    caller.list(O_CALLG, -1, "f", {});
    caller.gpr(2, caller.gpr(0));
    caller.finish();
    const Emitted emitted = emit({code, caller});
    const auto definitions = emitted.object.definitions();
    for (const char *name : {"f", "f_fast", "f_jb_sysv", "f_jb_fast"})
        check(definitions[emitted.object.ix.at(name)] >= 0, std::string("missing ") + name);
    const Image image(emitted.object);
    for (const char *entry : {"f", "caller"}) {
        State state = randomState(2);
        const u32 before = state.context.gpr[0];
        image.call(entry, &state);
        check(state.context.gpr[0] == before + 2, "setjmp function ran again");
        check(state.context.gpr[1] == u32(mix(before + 1, 2, 3)), "address of a function");
        check(entry[0] == 'f' || state.context.gpr[2] == before + 2, "return to the caller");
    }
}

void siteSlots() {
    for (bool spilled : {false, true}) {
        Code other("other"), code;
        other.sites = 1;
        other.finish();
        code.sites = 2;
        Pressure pressure(code, spilled);
        const int end = code.nlab++, function = code.reg(8), result = code.reg(), x = loadAt(code, word, inAt);
        Op &address = code.op(O_SYM, function);
        address.imm = code.sym("mix");
        address.sz = 8;
        code.list(O_HCALL, result, "indirect", {function, -11, x}); // writes to the second slot
        storeAt(code, result, outAt);
        code.op(O_MOVI, result).imm = 1;
        Op &o = code.op(O_BSLOT);
        o.args = 1;
        o.imm = -5;
        o.sub = C_E;
        o.lab = end;
        code.op(O_MOVI, result).imm = 0;
        code.op(O_LABEL).lab = end;
        storeAt(code, result, outAt + 8);
        pressure.release();
        code.finish();
        const Emitted emitted = emit({other, code});
        check(emitted.object.data.size() == 24, "call site slots");
        for (size_t i = 0; i < 24; i += 8)
            check(object_value<u64>(emitted.object.data, i) == 1, "first value of a slot");
        const Image image(emitted.object);
        for (u32 v : {0xfffffffbu, 5u}) { // only 32 bits of it are compared
            State state = randomState(6);
            state.in[0] = v;
            image.call("f", &state);
            check(u32(state.out[0]) == u32(mix(v, 2, 3)), "call through a slot");
            check(u32(state.out[1]) == (v == 0xfffffffb), "compare of a slot");
        }
    }
}

// ---- stack frames
struct Prologue {
    u32 size = 0, largest = 0; // largest = the longest way down without a touch
    std::vector<std::array<u32, 3>> saved; // distance from the caller's stack, and two registers. 32 and up are floats
    u32 record = ~0u;
};
// does what the instructions of a prologue do to the stack
Prologue follow(const Obj &o, const ArmFrame &frame) {
    Prologue result;
    u32 sp = 0, touched = 0, count = 0; // as distances from the caller's stack
    bool zero = false;
    for (u32 at = frame.begin; at < frame.begin + frame.prologue; at += 4) {
        const u32 code = object_value<u32>(o.text, at), imm = code >> 10 & 0xfff;
        auto touch = [&](u32 distance) { touched = std::max(touched, distance); };
        if ((code & 0xff8003ff) == 0xd10003ff) { // sub sp, sp
            sp += code >> 22 & 1 ? imm << 12 : imm;
            result.largest = std::max(result.largest, sp - touched);
        } else if (code == 0xf90003ff) // str xzr, [sp]
            touch(sp);
        else if ((code & 0xff8003ff) == 0x910003fd) // add x29, sp
            result.record = sp - imm;
        else if ((code & 0xffc003e0) == 0xa90003e0 || (code & 0xffc003e0) == 0x6d0003e0) { // stp
            const u32 place = sp - (code >> 15 & 0x3f) * 8, bank = code >> 30 & 1 && !(code >> 31) ? 32 : 0;
            result.saved.push_back({place, (code & 31) + bank, (code >> 10 & 31) + bank});
            touch(place);
        } else if ((code & 0xffe0001f) == 0x52800010) // mov w16
            count = code >> 5 & 0xffff;
        else if ((code & 0xffe0001f) == 0x72a00010)
            count |= (code >> 5 & 0xffff) << 16;
        else if ((code & 0x7fffffff) == 0x71000610) // subs x16, x16, #1
            zero = !--count;
        else if ((code & 0xff00001f) == 0x54000001) { // b.ne
            if (!zero)
                at += u32(int32_t(code << 8) >> 13) * 4 - 4;
        } else
            throw std::runtime_error("prologue instruction " + hex(code));
    }
    result.size = sp;
    return result;
}

void frames() {
    for (int bytes : {0, 8, 464, 480, 496, 512, 4088, 4096, 5000, 9 * 4096, 40000, 300000})
        for (bool calls : {false, true})
            for (bool pressed : {false, true}) {
                Code code;
                code.arrBytes = bytes;
                Pressure pressure(code, pressed);
                const int x = loadAt(code, wide, inAt), y = loadAt(code, word, inAt + 8);
                auto both = [&](u8 op) { // both ends of the array
                    int out = 0;
                    for (int at : {0, bytes - 8})
                        if (bytes) {
                            const int v = op == O_STS ? -1 : code.reg(8);
                            Op &o = code.op(op, v, op == O_STS ? x : -1);
                            o.imm = at;
                            o.sz = 8;
                            if (v >= 0)
                                storeAt(code, v, outAt + 8 * out++);
                        }
                };
                both(O_STS);
                if (bytes >= 16)
                    for (u8 size : {1, 2, 4}) {
                        Op &o = code.op(O_STS, -1, y);
                        o.imm = bytes - 8 + size;
                        o.sz = size;
                    }
                if (calls) {
                    const int d = code.reg();
                    code.list(O_HCALL, d, "mix", {y, y, y});
                    storeAt(code, d, outAt + 64);
                }
                both(O_LDS);
                pressure.release();
                code.finish();
                const Program program(code);
                const std::string where = "frame of " + std::to_string(bytes) + (calls ? " with a call" : "") + (pressed ? " with saved registers" : "");
                const ArmFrame &frame = program.object().frames[0];
                const Prologue prologue = follow(program.object(), frame);
                check(frame.linked == (calls || pressed), where + ": record");
                check(prologue.size == frame.size && prologue.largest <= 4096, where + ": size or probes");
                check(frame.begin == program.object().definitions()[program.object().ix.at("f_fast")], where + ": begin");
                check(frame.end == program.object().text.size(), where + ": end");
                std::vector<std::array<u32, 3>> wanted;
                u8 gprs = 0, fprs = 0;
                if (frame.linked) {
                    check(prologue.record == 16, where + ": x29");
                    wanted.push_back({16, 29, 30});
                    const u64 used = program.made().used;
                    for (u32 row = 19; row < 48; row += row == 27 ? 13 : 2) // x19 and up, then d8 and up
                        if (used >> row & 3) {
                            (row < 32 ? gprs : fprs) |= u8(1 << (row < 32 ? row - 19 : row - 40) / 2);
                            wanted.push_back({u32(wanted.size()) * 16 + 16, row + 1, row});
                        }
                }
                check(prologue.saved == wanted && frame.gprs == gprs && frame.fprs == fprs, where + ": saved registers");
                check(!pressed || (gprs == 0x1c && fprs == 0xf), where + ": not every register is used");
                program.compare(randomState(8));
            }
}

// conditional jumps only reach 1 mib
void farJumps() {
    Code code;
    const int x = loadAt(code, word, inAt), y = loadAt(code, word, inAt + 8), at = loadAt(code, word, inAt + 16), v = code.reg();
    const int ends[] = {code.nlab++, code.nlab++, code.nlab++};
    auto jump = [&](int a, int b, u8 cc, int to) {
        Op &o = code.op(O_BR, -1, a, b);
        o.sub = cc;
        o.lab = to;
        if (b < 0)
            o.fl = F_IMMB;
    };
    jump(x, -1, C_E, ends[0]);
    jump(x, y, C_L, ends[1]);
    code.load(v, at, 0, 4); // its slow path is behind everything
    storeAt(code, v, outAt);
    jump(y, -1, C_NE, ends[2]);
    for (u32 i = 0; i < 90000; ++i) { // three instructions each
        Op &o = code.op(O_STCI);
        o.lab = outAt + 8 + int(i % 64) * 4;
        o.imm = i * 0x10001 + 0x12340001;
    }
    for (int i = 0; i < 3; ++i) {
        code.op(O_LABEL).lab = ends[i];
        Op &o = code.op(O_STCI);
        o.lab = outAt + 400 + i * 4;
        o.imm = i + 1;
    }
    code.finish();
    const Program program(code);
    check(program.object().text.size() > 1 << 20 && program.object().frames.size() == 1, "size of a long function");
    State start = randomState(12);
    for (const Row &row : {Row{0, 0, ram}, Row{1, 2, ram}, Row{2, 1, ram}, Row{2, 1, 0xcc008000}, Row{2, 0, 0xcc008000}}) {
        std::copy(row.begin(), row.end(), start.in);
        program.compare(start);
    }
}

// ---- what is not understood stops the build
void refuses() {
    auto refused = [](const std::string &why, const std::function<void(Code &)> &fill) {
        Code code;
        code.arrBytes = 16;
        fill(code);
        code.finish();
        std::string got = "nothing";
        try {
            emit({code});
        } catch (const Bail &bail) {
            got = bail.why;
        }
        check(got == why, "expected " + why + ", got " + got);
    };
    auto guard = [](Code &code, u8 op, u32 mask) { code.op(op).imm = mask; };
    refused("wide immediate", [](Code &code) { code.storeImm(code.gpr(0), 0, 1, 8); });
    refused("wide immediate", [](Code &code) {
        const int d = code.reg(8);
        code.imm(O_ALU, d, loadAt(code, wide, inAt), i64(1) << 40).sz = 8;
        storeAt(code, d, inAt);
    });
    refused("access width", [](Code &code) { code.store(code.gpr(0), 0, code.gpr(1), 3); });
    refused("word access", [](Code &code) {
        Op &o = code.list(O_STW, -1, "", {code.gpr(0), code.gpr(1), code.gpr(2)});
        o.a = code.args[0];
        o.sz = 12;
    });
    refused("saved register", [](Code &code) {
        const int x = code.gpr(0), y = loadAt(code, wide, inAt);
        Op &o = code.list(O_STW, -1, "", {x, x, x, y});
        o.a = x;
        o.sz = 16;
    });
    refused("unpaired fpr guard", [&](Code &code) { guard(code, O_UNGUARD, 1); });
    refused("unpaired fpr guard", [&](Code &code) {
        guard(code, O_GUARD, 1);
        guard(code, O_UNGUARD, 2);
    });
    refused("open fpr guard", [&](Code &code) { guard(code, O_GUARD, 1); });
    refused("result index", [](Code &code) {
        const int d = code.reg();
        code.op(O_RES, d).sub = 3;
        code.gpr(0, d);
    });
    refused("float argument of a state-free call", [](Code &code) { code.list(O_CALLS, -1, "g", {code.fpr(0)}); });
    refused("argument", [](Code &code) { code.list(O_HCALL, -1, "mix", {-3}); });
    refused("condition", [](Code &code) {
        const int d = code.reg();
        code.op(O_SET, d, code.gpr(0), code.gpr(1)).sub = C_P;
        code.gpr(0, d);
    });
    refused("float condition", [](Code &code) {
        const int d = code.reg();
        code.op(O_SETF, d, code.fpr(0), code.fpr(1)).sub = C_E;
        code.gpr(0, d);
    });
    refused("op " + std::to_string(O_SPLAT), [](Code &code) {
        const int d = code.real();
        code.op(O_SPLAT, d, code.fpr(0));
        code.fpr(0, d);
    });
}

// ---- encodings against those of other assemblers
void encodings() {
    Obj object;
    Arm a(object);
    std::string wrong;
    auto expect = [&](const char *text, u32 wanted, auto write) {
        object.text.clear();
        write();
        if (object.text.size() != 4 || object_value<u32>(object.text, 0) != wanted)
            wrong += std::string("\n  ") + text;
    };
#define IS(text, wanted, code) expect(text, wanted, [&] { a.code; })
    IS("ret", 0xd65f03c0, ret());
    IS("br x16", 0xd61f0200, br(16));
    IS("blr x9", 0xd63f0120, blr(9));
    IS("adr x9, #0", 0x10000009, adr(9));
    IS("mov x0, x1", 0xaa0103e0, mov(0, 1, 1));
    IS("mov w0, w1", 0x2a0103e0, mov(0, 1));
    IS("mov w1, w1", 0x2a0103e1, zeroExtend(1, 1));
    IS("mov x29, sp", 0x910003fd, movSp(29, Arm::SP));
    IS("mov w0, #1", 0x52800020, movi(0, 1));
    IS("mov w0, #-1", 0x12800000, movi(0, 0xffffffff));
    IS("mov x0, #-1 (movn, lsl 48)", 0x92e00000, movi64(0, ~0ull));
    IS("sub sp, sp, #16", 0xd10043ff, addi(Arm::SP, Arm::SP, -16, 1));
    IS("add sp, sp, #16", 0x910043ff, addi(Arm::SP, Arm::SP, 16, 1));
    IS("add x0, x0, #1, lsl #12", 0x91400400, addi(0, 0, 4096, 1));
    IS("add w0, w1, w2", 0x0b020020, arith(Arm::ADD, 0, 1, 2));
    IS("sub x0, x1, x2", 0xcb020020, arith(Arm::SUB, 0, 1, 2, 1));
    IS("add x0, x1, w2, uxtw", 0x8b224020, addExtended(0, 1, 2));
    IS("cmp w0, #0", 0x7100001f, cmpi(0, 0));
    IS("cmn w0, #1", 0x3100041f, cmpi(0, -1));
    IS("cmp x0, x1", 0xeb01001f, cmp(0, 1, 1));
    IS("ccmp x10, #0, #4, eq", 0xfa400944, ccmpi(Arm::EQ, 10, 0, 4, 1));
    IS("cset w0, eq", 0x1a9f17e0, cset(Arm::EQ, 0));
    IS("cset w0, ne", 0x1a9f07e0, cset(Arm::NE, 0));
    IS("csel w0, w1, w2, eq", 0x1a820020, csel(Arm::EQ, 0, 1, 2));
    IS("and w0, w0, #1", 0x12000000, logici(Arm::AND, 0, 0, 1));
    IS("and w0, w0, #0xff", 0x12001c00, logici(Arm::AND, 0, 0, 0xff));
    IS("and x0, x0, #-16", 0x927cec00, logici(Arm::AND, 0, 0, ~15ull, 1));
    IS("orr w0, w0, #1", 0x32000000, logici(Arm::ORR, 0, 0, 1));
    IS("eor w0, w0, #1", 0x52000000, logici(Arm::EOR, 0, 0, 1));
    IS("tst w0, #1", 0x7200001f, tsti(0, 1));
    IS("mvn w0, w0", 0x2a2003e0, mvn(0, 0));
    IS("neg w0, w0", 0x4b0003e0, neg(0, 0));
    IS("lsl w0, w0, #1", 0x531f7800, lsl(0, 0, 1));
    IS("lsl x0, x0, #1", 0xd37ff800, lsl(0, 0, 1, 1));
    IS("lsr w0, w0, #1", 0x53017c00, lsr(0, 0, 1));
    IS("lsr x0, x0, #1", 0xd341fc00, lsr(0, 0, 1, 1));
    IS("asr w0, w0, #1", 0x13017c00, asr(0, 0, 1));
    IS("ror w0, w0, #1", 0x13800400, ror(0, 0, 1));
    IS("uxtb w0, w0", 0x53001c00, ubfx(0, 0, 0, 8));
    IS("sxth w0, w0", 0x13003c00, sbfx(0, 0, 0, 16));
    IS("sxtw x0, w0", 0x93407c00, sbfx(0, 0, 0, 32, 1));
    IS("bfi w0, w1, #4, #4", 0x331c0c20, bfi(0, 1, 4, 4));
    IS("mul x0, x0, x1", 0x9b017c00, two(Arm::MUL, 0, 0, 1, 1));
    IS("clz w0, w0", 0x5ac01000, clz(0, 0));
    IS("rev w0, w0", 0x5ac00800, rev(0, 0));
    IS("rev x0, x0", 0xdac00c00, rev(0, 0, 1));
    IS("rev16 w0, w0", 0x5ac00400, rev16(0, 0));
    IS("ldr w0, [x0]", 0xb9400000, ldr(0, 0, 0));
    IS("ldr x0, [x0]", 0xf9400000, ldr(0, 0, 0, 8));
    IS("ldrb w0, [x0]", 0x39400000, ldr(0, 0, 0, 1));
    IS("ldrh w0, [x0]", 0x79400000, ldr(0, 0, 0, 2));
    IS("ldur w0, [x0, #-4]", 0xb85fc000, ldr(0, 0, -4));
    IS("str x0, [sp, #8]", 0xf90007e0, str(0, Arm::SP, 8, 8));
    IS("str xzr, [sp]", 0xf90003ff, str(Arm::ZR, Arm::SP, 0, 8));
    IS("ldr w0, [x1, w2, uxtw]", 0xb8624820, accessIndexed(true, false, 0, 1, 2, 4, Arm::UXTW));
    IS("ldr x0, [x1, x2, lsl #3]", 0xf8627820, accessIndexed(true, false, 0, 1, 2, 8, Arm::LSL, true));
    IS("ldr s0, [x0]", 0xbd400000, ldrf(0, 0, 0, 4));
    IS("ldr d0, [x0]", 0xfd400000, ldrf(0, 0, 0, 8));
    IS("ldr q0, [x0]", 0x3dc00000, ldrf(0, 0, 0, 16));
    IS("str q0, [x0]", 0x3d800000, strf(0, 0, 0, 16));
    IS("stp x29, x30, [sp, #-16]!", 0xa9bf7bfd, pair(false, false, 29, 30, Arm::SP, -16, Arm::PRE));
    IS("ldp x29, x30, [sp], #16", 0xa8c17bfd, pair(true, false, 29, 30, Arm::SP, 16, Arm::POST));
    IS("stp d8, d9, [sp, #-16]!", 0x6dbf27e8, pair(false, true, 8, 9, Arm::SP, -16, Arm::PRE));
    IS("ldp q0, q1, [x0]", 0xad400400, pairq(true, 0, 1, 0, 0));
    IS("fadd s0, s0, s1", 0x1e212800, fop(Arm::FADD, false, 0, 0, 1));
    IS("fsub d0, d0, d1", 0x1e613800, fop(Arm::FSUB, true, 0, 0, 1));
    IS("fmul d0, d0, d1", 0x1e610800, fop(Arm::FMUL, true, 0, 0, 1));
    IS("fdiv d0, d0, d1", 0x1e611800, fop(Arm::FDIV, true, 0, 0, 1));
    IS("fmadd s0, s0, s1, s2", 0x1f010800, fmadd(false, 0, 0, 1, 2));
    IS("fnmsub s0, s0, s1, s2", 0x1f218800, fnmsub(false, 0, 0, 1, 2));
    IS("fmov d0, d1", 0x1e604020, fmov(0, 1));
    IS("fabs d0, d0", 0x1e60c000, fabs(true, 0, 0));
    IS("fneg d0, d0", 0x1e614000, fneg(true, 0, 0));
    IS("fcvt d0, s0", 0x1e22c000, widen(0, 0));
    IS("fcvt s0, d0", 0x1e624000, narrow(0, 0));
    IS("fcmp d0, d1", 0x1e612000, fcmp(true, 0, 1));
    IS("fcmp d0, #0.0", 0x1e602008, fcmpZero(true, 0));
    IS("fmov x0, d0", 0x9e660000, fromFloat(0, 0, 8));
    IS("fmov d0, x0", 0x9e670000, toFloat(0, 0, 8));
    IS("fmov w0, s0", 0x1e260000, fromFloat(0, 0, 4));
    IS("fmov s0, w0", 0x1e270000, toFloat(0, 0, 4));
    IS("fadd v0.2s, v0.2s, v1.2s", 0x0e21d400, vop(Arm::VADD, 0, 0, 1));
    IS("fsub v0.2s, v0.2s, v1.2s", 0x0ea1d400, vop(Arm::VSUB, 0, 0, 1));
    IS("fmul v0.2s, v0.2s, v1.2s", 0x2e21dc00, vop(Arm::VMUL, 0, 0, 1));
    IS("fdiv v0.2s, v0.2s, v1.2s", 0x2e21fc00, vop(Arm::VDIV, 0, 0, 1));
    IS("fmla v0.2s, v1.2s, v2.2s", 0x0e22cc20, vop(Arm::VMLA, 0, 1, 2));
    IS("zip1 v0.2s, v0.2s, v1.2s", 0x0e813800, vop(Arm::ZIP1, 0, 0, 1));
    IS("zip2 v0.2s, v0.2s, v1.2s", 0x0e817800, vop(Arm::ZIP2, 0, 0, 1));
    IS("rev64 v0.8b, v0.8b", 0x0e200800, vop(Arm::REV64, 0, 0));
    IS("rev32 v0.16b, v0.16b", 0x6e200800, vop(Arm::REV32, 0, 0, true));
    IS("ushr v0.2s, v0.2s, #1", 0x2f3f0400, shiftRight32(0, 0, 1));
    IS("ext v0.8b, v0.8b, v1.8b, #4", 0x2e012000, ext4(0, 0, 1));
    IS("dup v0.2s, v0.s[1]", 0x0e0c0400, dupLane(0, 0, 1));
    IS("mov s0, v0.s[1]", 0x5e0c0400, getLane(0, 0, 1));
    IS("mov v0.s[1], v1.s[0]", 0x6e0c0420, setLane(0, 1, 1, 0));
    IS("mov w0, v0.s[1]", 0x0e0c3c00, laneToInt(0, 0, 1));
    IS("mov v0.s[1], w0", 0x4e0c1c00, intToLane(0, 1, 0));
    IS("movi d0, #0", 0x2f00e400, fzero(0));
    IS("movi v0.2s, #0x80, lsl #16", 0x0f044400, minNormal32(0));
#undef IS
    check(wrong.empty(), "wrong encodings:" + wrong);
}

// ---- random programs with everything in them
class ArmGenerator : public Generator {
    std::vector<int> reals, numbers, pairs; // singles, doubles, two singles
    std::vector<int> narrowed;              // singles that go back into pairs, never into arithmetic
    int io = -1;                            // address of a device

    int any(const std::vector<int> &list) { return list[size_t(pick(int(list.size())))]; }
    Op &number(u8 op, int d, int a, int b = -1, int c = -1) {
        Op &o = code.op(op, d, a, b, c);
        o.sz = 8;
        return o;
    }
    Op &place(Op &o) { // anywhere in the page, or a register of the device
        o.a = pick(8) ? base : io;
        o.imm = pick(250) * 4;
        return o;
    }
    int field(int v) override {
        const int bits = code.reg();
        code.imm(O_ALU, bits, v, 15).sub = A_AND;
        return bits;
    }
    void open() override {
        io = code.constant(0xcc008000);
        for (int i = 0; i < 6; ++i)
            reals.push_back(code.loadFpr(i, 4));
        for (int i = 6; i < 14; ++i)
            numbers.push_back(code.fpr(i));
        for (int i = 14; i < 32; ++i)
            pairs.push_back(code.fpr(i));
        for (int i = 0; i < 3; ++i) {
            narrowed.push_back(code.real(4));
            number(O_NARROW, narrowed.back(), numbers[size_t(i)]);
        }
    }
    void close() override {
        for (int i = 0; i < 32; ++i)
            code.fpr(i, i < 6 ? reals[size_t(i)] : i < 14 ? numbers[size_t(i - 6)] : pairs[size_t(i - 14)]);
        for (size_t i = 0; i < narrowed.size(); ++i)
            storeAt(code, narrowed[i], outAt + int(i) * 8);
    }
    void statement() override {
        if (pick(2))
            return Generator::statement();
        const u8 sub = u8(pick(4)), cc = Generator::any<u8>({C_A, C_AE, C_B, C_BE, C_FEQ, C_FNE, C_P});
        const int r = any(reals), n = any(numbers), p = any(pairs);
        switch (pick(20)) {
        case 0: code.op(O_FBIN, r, any(reals), any(reals)).sub = sub; break;
        case 1: number(O_FBIN, n, any(numbers), any(numbers)).sub = sub; break;
        case 2: {
            Op &o = number(O_FBIN, r, any(numbers), any(numbers));
            o.sub = sub;
            o.fl = F_MIN;
            break;
        }
        case 3: code.op(O_FMAS, r, any(reals), any(reals), any(reals)).fl = u8((sub & 1 ? F_SUBT : 0) | (sub & 2 ? F_NEG : 0)); break;
        case 4: number(O_PBIN, p, any(pairs), any(pairs)).sub = sub; break;
        case 5: number(O_PFMA, p, any(pairs), any(pairs), any(pairs)).fl = sub & 1 ? F_SUBT : 0; break;
        case 6: number(sub & 1 ? O_PNEG : O_PABS, p, any(pairs)); break;
        case 7: number(O_MERGE, p, any(pairs), any(pairs)).sub = sub; break;
        case 8: number(sub & 1 ? O_BC0 : O_BC1, p, any(pairs)); break;
        case 9: number(O_PACK, p, sub & 1 ? any(reals) : any(narrowed), sub & 2 ? any(reals) : any(narrowed)); break;
        case 10: number(sub & 1 ? O_NARROW : O_GETPS0, any(narrowed), sub & 1 ? n : p); break;
        case 11: code.op(O_WIDEN, n, sub & 1 ? any(reals) : any(narrowed)); break;
        case 12: number(sub & 1 ? O_F25 : sub & 2 ? O_FNEG : O_FABS, n, any(numbers)); break;
        case 13: number(O_FORCES, r, n); break;
        case 14: number(O_CVS, value(), n); break;
        case 15: {
            Op &o = code.op(sub & 1 ? O_SETF : O_CRF, value());
            const bool doubles = sub & 2, set = o.code == O_SETF;
            const int a = doubles ? any(numbers) : any(reals), b = doubles ? any(numbers) : any(reals);
            o.sz = doubles ? 8 : 4;
            o.a = set ? a : value();
            o.b = set ? b : a;
            o.c = set ? -1 : b;
            o.sub = set ? cc : 0;
            o.lab = set ? -1 : pick(8) * 4;
            break;
        }
        case 16: {
            const bool load = sub & 1;
            Op &o = place(code.op(load ? O_LDG : O_STG, load ? r : -1, -1, load ? -1 : r));
            o.fl = load ? 0 : F_CHK;
            break;
        }
        case 17: {
            const bool load = sub & 1;
            Op &o = place(number(load ? O_LDG : O_STG, load ? n : -1, -1, load ? -1 : n));
            o.fl = load ? 0 : F_CHK;
            break;
        }
        case 18: {
            const u8 op = sub < 2 ? O_LDPAIR : sub == 2 ? O_STPAIR : O_STSCP;
            place(number(op, sub < 2 ? p : -1, -1, sub < 2 ? -1 : sub == 2 ? p : n)).fl = F_CHK;
            break;
        }
        case 19: {
            const int a = value(), b = value(), c = value();
            code.list(O_HCALL, value(), "mix", {a, b, c});
            break;
        }
        }
    }

  public:
    using Generator::Generator;
};

void randomPrograms() {
    for (u32 seed = 1; seed <= 400; ++seed) {
        const Code code = ArmGenerator(seed).make(4 + int(seed % 24));
        State start = randomState(seed);
        std::mt19937 random(seed);
        for (u32 &x : start.context.gpr)
            if (!(random() % 4))
                x = random() % 3 - 1;
        for (int i = 0; i < 32; ++i) { // ordinary numbers and special ones
            const Row &list = i < 6 ? singles : i < 14 ? doubles : pairValues;
            start.context.fpr[i] = value<double>(list[random() % list.size()]);
        }
        try {
            Program(code).compare(start, false);
        } catch (const Bail &bail) {
            throw std::runtime_error("program " + std::to_string(seed) + ": " + bail.why);
        } catch (const std::exception &error) {
            throw std::runtime_error("program " + std::to_string(seed) + ": " + error.what());
        }
    }
}
} // namespace

int main() {
    g_windows = false;
    g_arm64 = true;
#ifdef __APPLE__
    g_macos = true;
#endif
    const std::pair<const char *, void (*)()> tests[] = {
        {"encodings", encodings},
        {"refused ops", refuses},
        {"wrappers keep registers", wrappersKeepRegisters},
        {"integer arithmetic", integerArithmetic},
        {"constants", constants},
        {"shifts", shifts},
        {"compares", compares},
        {"condition fields", conditionFields},
        {"float arithmetic", floatArithmetic},
        {"fused arithmetic", fusedArithmetic},
        {"float moves and conversions", floatMoves},
        {"float compares", floatCompares},
        {"ordinary numbers", ordinaryNumbersStayInline},
        {"loads", loads},
        {"stores", stores},
        {"copies", copies},
        {"words", wordAccesses},
        {"saved registers", savedRegisters},
        {"pairs", pairAccesses},
        {"helper calls", helperCalls},
        {"stack arguments", stackArguments},
        {"state-free calls", stateFreeCalls},
        {"tail calls", tailCalls},
        {"guards", guards},
        {"call at the end of a guard", noTailCallUnderAGuard},
        {"setjmp entry", setjmpEntry},
        {"call site slots", siteSlots},
        {"frames", frames},
        {"far jumps", farJumps},
        {"random programs", randomPrograms},
    };
    try {
        mapGuest();
    } catch (const std::exception &error) {
        std::printf("setup: %s\n", error.what());
        return 1;
    }
    int failed = 0;
    for (auto [name, test] : tests) {
        std::string error;
        try {
            test();
        } catch (const Bail &bail) {
            error = "refused: " + bail.why;
        } catch (const std::exception &problem) {
            error = problem.what();
        }
        std::printf(error.empty() ? "ok: %s\n" : "failed: %s: %s\n", name, error.c_str());
        std::fflush(stdout);
        failed += !error.empty();
    }
    return failed != 0;
}
