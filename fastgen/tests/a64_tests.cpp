// runs the emitted arm64 code on this machine and compares every bit with plain c++
#include "a64.h"
#include "call_programs.h"
#include "guest_float.h"
#include <algorithm>
#include <arm_neon.h>
#include <functional>
#include <span>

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

} // namespace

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

namespace {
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

// calls a function in the guest's float mode, with the 18 registers it has to keep from the list. what they are
// afterwards goes behind that, and then what the stack is off by
void callKept(const void *function, void *context, u64 *registers) __asm__("call_kept");
}
asm(R"(
.macro kept op, at
    \op x19, x20, [\at]
    \op x21, x22, [\at, #16]
    \op x23, x24, [\at, #32]
    \op x25, x26, [\at, #48]
    \op x27, x28, [\at, #64]
    \op d8, d9, [\at, #80]
    \op d10, d11, [\at, #96]
    \op d12, d13, [\at, #112]
    \op d14, d15, [\at, #128]
.endm
.text
.p2align 4
.globl call_kept
call_kept:
    stp x29, x30, [sp, #-176]!
    mov x29, sp
    add x9, x29, #32
    kept stp, x9
    mrs x10, fpcr
    stp x2, x10, [x29, #16]
    orr x10, x10, #0x1000000
    msr fpcr, x10
    kept ldp, x2
    mov x16, x0
    mov x0, x1
    blr x16
    ldp x9, x10, [x29, #16]
    msr fpcr, x10
    add x9, x9, #144
    kept stp, x9
    mov x10, sp
    sub x10, x29, x10
    str x10, [x9, #144]
    mov sp, x29
    add x9, x29, #32
    kept ldp, x9
    ldp x29, x30, [sp], #176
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

const std::map<std::string, const void *> &externals() {
#define ENTRY(name) {"fgs_" #name, reinterpret_cast<const void *>(&fgs_##name)},
    static const std::map<std::string, const void *> table{WRAPPERS(ENTRY) FUNCTION(fg_enter), CALL_FUNCTIONS};
    return table;
}
Bytes farJump(const void *to) {
    Bytes jump;
    append_value(jump, 0x58000050u); // ldr x16, the address behind these two
    append_value(jump, 0xd61f0200u); // br x16
    append_value(jump, u64(to));
    return jump;
}
void relocate(const Reloc &r, u8 *at, u64 to) {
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

// what comes after this rarely runs, so that has to live on the stack
Pressure pressed(Code &code, bool on) {
    Pressure held(code, 0, on ? 22 : 0, on ? 30 : 0); // a few more than there are registers
    if (!on)
        return held;
    const int head = code.nlab++;
    code.op(O_LABEL).lab = head;
    held.release();
    for (int i = 0; i < 3; ++i) { // loops that end right away
        Op &o = code.op(O_BR, -1, held.ints[0], held.ints[0]);
        o.sub = C_NE;
        o.lab = head;
    }
    code.warmEnd = int(code.ops.size());
    return held;
}

namespace {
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
    Model(const Code &program, void *context) : Interpreter(program, context, flat) {}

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
        return o.code == O_BRF ? floats(o) : Interpreter::taken(o);
    }
    static const guest::Format &format(const Op &o) { return o.sz == 8 ? guest::full : guest::single; }
    bool floats(const Op &o) const { return ordered(o.sub, guest::order(format(o), v[o.a], v[o.b])); }

    void other(const Op &o) override {
        const bool wide = o.sz == 8;
        const u64 a = o.a < 0 ? 0 : v[o.a], b = o.b < 0 ? 0 : v[o.b], c = o.c < 0 ? 0 : v[o.c];
        constexpr u64 signs = 0x8000000080000000;
        switch (o.code) {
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
Obj emit(const std::vector<Code> &functions) {
    Obj o;
    for (Code code : functions) {
        ArmBack(code, o).run();
        o.guards(o.frames.size() - 1); // checks the frame
    }
    return o;
}
void call(const Image &image, const std::string &name, void *context) {
    u64 registers[18 + 18 + 1];
    for (u64 i = 0; i < 18; ++i)
        registers[i] = (i + 1) * 0x0123456789abcdef;
    callKept(image.entry(name), context, registers);
    check(!std::memcmp(registers, registers + 18, 18 * 8), name + " changed a register");
    check(!registers[36], name + " moved the stack");
}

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
    const Code code;
    bool memory = false;
    Obj emit() {
        Obj object;
        ArmBack back(made, object);
        back.run();
        copied = back.raw;
        return object;
    }

  public:
    Code made; // after the backend worked on it
    std::vector<u8> copied; // values that stay in guest order

  private:
    const Image image;

  public:
    explicit Program(const Code &program) : code(program), made(program), image(emit()) {
        for (const Op &o : code.ops)
            memory |= o.code == O_STG || o.code == O_STW || o.code == O_STPAIR || o.code == O_STSCP;
    }

    // reads = false ignores those of values nobody looks at
    void compare(const State &start, bool reads = true) const {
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
        call(image, "f", &actual);
        const auto actualEvents = finish();
        const Bytes actualBytes = memory ? copyWindows() : Bytes{};
        if (memory)
            putWindows(before);

        u32 x[sizeof(State) / 4], y[sizeof(State) / 4];
        std::memcpy(x, &actual, sizeof x);
        std::memcpy(y, &wanted, sizeof y);
        for (int i = 0; i < int(std::size(x)); ++i)
            if (x[i] != y[i])
                throw std::runtime_error("context word " + std::to_string(i * 4) + " is " + hex(x[i]) + ", not " + hex(y[i]));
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

// many results from the same inputs
struct Bench {
    Code code;
    std::vector<int> in;
    int next = 0;

    void keep(int v) {
        check(next < outputs, "too many results");
        storeAt(code, v, outAt + 8 * next++);
    }
    int make(Kind out, u8 op, u8 sub, u8 size, u8 flags, std::vector<int> from, i64 imm = 0) {
        const int d = code.value(out.fp, out.size);
        from.resize(4, -1);
        Op &o = code.op(op, d, from[0], from[1], from[2]);
        o.e = from[3];
        o.sub = sub;
        o.sz = size;
        o.fl = flags;
        o.imm = imm;
        o.args = op == O_SEL ? out.size : 0;
        keep(d);
        return d;
    }
    // whether a jump is taken
    void jump(u8 op, u8 condition, u8 size, int a, int b) {
        const int end = code.nlab++, result = code.constant(1);
        Op &o = code.op(op, -1, a, b);
        o.sub = condition;
        o.sz = size;
        o.lab = end;
        code.op(O_MOVI, result).imm = 0;
        code.op(O_LABEL).lab = end;
        keep(result);
    }
};
// with everything in registers, and with everything on the stack
void everywhere(const std::vector<Kind> &kinds, const std::vector<Row> &rows, const std::function<void(Bench &)> &fill,
                const std::function<void(const Program &)> &look = {}) {
    for (bool spilled : {false, true}) {
        Bench bench;
        Pressure held = pressed(bench.code, spilled);
        for (size_t i = 0; i < kinds.size(); ++i)
            bench.in.push_back(loadAt(bench.code, kinds[i], inAt + int(i) * 8));
        fill(bench);
        held.release();
        bench.code.finish();
        const Program program(bench.code);
        if (look)
            look(program);
        State start = randomState(u32(bench.code.ops.size()));
        for (const Row &row : rows) {
            std::copy(row.begin(), row.end(), start.in);
            try {
                program.compare(start);
            } catch (const std::exception &error) {
                std::string text = spilled ? "on the stack," : "in registers,";
                for (u64 x : row)
                    text += " " + hex(x);
                throw std::runtime_error(text + ": " + error.what());
            }
        }
    }
}

// ---- integers
const Row words{0, 1, 2, 0x1f, 0x20, 0x7f, 0x80, 0xffff, 0x8000, 0x12345678, 0x7fffffff, 0x80000000, 0xfffffffe, 0xffffffff};
const Row longs{0, 1, 0x3f, 0x80000000, 0xffffffff, 0x100000000, 0x123456789abcdef0, 0x7fffffffffffffff,
                0x8000000000000000, 0xffffffff00000000, 0xffffffff80000000, 0xffffffffffffffff};
// with and without an encoding as an immediate of an addition or a logic op
const i64 immediates[] = {0,      1,      -1,        2,         0xff,       -0x100,     4095,       4096,        -4095,       -4096,
                          4097,   0xfff000, 0xfff001, 0x1000000, 0x55555555, 0x00ff00ff, 0x12345678, -0x12345678, INT32_MAX,   INT32_MIN,
                          INT32_MIN + 1};

void integers() {
    for (Kind kind : {word, wide}) {
        const Row &numbers = kind == wide ? longs : words;
        const u8 size = kind.size;
        everywhere({kind, kind, word, word}, combine({numbers, numbers, words, words}, 400), [&](Bench &b) {
            const int x = b.in[0], y = b.in[1], c = b.in[2], e = b.in[3];
            for (u8 sub : {A_ADD, A_SUB, A_AND, A_OR, A_XOR}) {
                b.make(kind, O_ALU, sub, size, 0, {x, y});
                for (i64 v : immediates)
                    b.make(kind, O_ALU, sub, size, F_IMMB, {x}, v);
            }
            b.make(kind, O_IMUL, 0, size, 0, {x, y});
            for (i64 v : immediates)
                b.make(kind, O_IMUL, 0, size, F_IMMB, {x}, v);
            for (u8 op : {O_NOT, O_NEG, O_MOV})
                b.make(kind, op, 0, size, 0, {x});
            for (u8 sub : {S_ROL, S_SHL, S_SHR, S_SAR}) {
                for (int count : {1, 8, 31, 32, 63})
                    if (count < size * 8)
                        b.make(kind, O_SH, sub, size, 0, {x}, count);
                b.make(kind, O_SHV, sub, size, 0, {x, c});
                if (kind == word && sub != S_ROL)
                    b.make(kind, O_SHV, sub, size, F_CHK, {x, c});
            }
            for (u8 cc : {C_B, C_AE, C_E, C_NE, C_BE, C_A, C_L, C_GE, C_LE, C_G}) {
                for (bool test : {false, true}) {
                    b.make(word, test ? O_SETT : O_SET, cc, size, 0, {x, y});
                    b.make(word, O_SEL, cc, size, test ? F_NEG : 0, {x, y, c, e});
                    b.jump(test ? O_BT : O_BR, cc, size, x, y);
                }
                for (i64 v : {i64(0), i64(-1), i64(4096), i64(0x12345678), i64(INT32_MIN)})
                    b.make(word, O_SET, cc, size, F_IMMB, {x}, v);
            }
            b.make(kind, O_SEL, C_L, size, 0, {x, y, x, y});
        });
    }
    everywhere({word}, {{0}}, [](Bench &b) {
        for (u64 v : {0ull, 0xffffffffull, 0x100000000ull, ~0ull, 0xffffffff00000000ull, 0xffff123400005678ull,
                      0x1234000000005678ull, 0x0000ffff00000000ull, 0xfffffffffffedcbaull, 1ull << 63, 0x123456789abcdef0ull,
                      0x55555555ull, 0xffff1234ull, 0xfffeffffull})
            for (Kind kind : {word, wide})
                b.make(kind, O_MOVI, 0, kind.size, 0, {}, kind == word ? i64(u32(v)) : i64(v));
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

void floats() {
    std::vector<Row> rows = combine({singles, singles, singles, doubles, doubles, pairValues, pairValues, pairValues}, 6000);
    auto add = [&](u64 a, u64 c, u64 b) { // both lanes, and the low one as singles
        rows.push_back({u32(a), u32(c), u32(b), 0x3ff8000000000000, 0x4008000000000000, a, c, b});
    };
    for (const Row &sum : closeSums(1000))
        add(sum[0], sum[1], sum[2]);
    // flushed inputs hide behind a result of the smallest normal number
    for (u64 b : {0x00800000ull, 0x80800000ull})
        for (u64 a : {0x00000001ull, 0x80000001ull, 0x007fffffull})
            add(a << 32 | 0x3f800000, 0x4b8000003f800000, b << 32 | 0x3f800000);
    auto fill = [](Bench &b) {
        const int x = b.in[0], y = b.in[1], z = b.in[2], p = b.in[3], q = b.in[4], r = b.in[5], s = b.in[6], t = b.in[7];
        for (u8 sub = 0; sub < 4; ++sub) {
            for (u8 flags : {0, int(F_PURE)}) {
                b.make(real4, O_FBIN, sub, 4, flags, {x, y});
                b.make(real8, O_FBIN, sub, 8, flags, {p, q});
            }
            b.make(real4, O_FBIN, sub, 8, F_MIN, {p, q});
            b.make(real8, O_PBIN, sub, 8, 0, {r, s});
            b.make(real8, O_MERGE, sub, 8, 0, {r, s});
            b.make(real4, O_FMAS, 0, 4, u8((sub & 1 ? F_SUBT : 0) | (sub & 2 ? F_NEG : 0)), {x, y, z});
        }
        for (u8 flags : {0, int(F_SUBT)})
            b.make(real8, O_PFMA, 0, 8, flags, {r, s, t});
        for (u8 op : {O_FMOV, O_FNEG, O_FABS}) {
            b.make(real4, op, 0, 4, 0, {x});
            b.make(real8, op, 0, 8, 0, {p});
        }
        for (u8 op : {O_SS2SD, O_WIDEN})
            b.make(real8, op, 0, 4, 0, {x});
        for (u8 op : {O_SD2SS, O_FORCES})
            b.make(real4, op, 0, 8, 0, {p});
        b.make(real8, O_F25, 0, 8, 0, {p});
        b.make(word, O_CVS, 0, 8, 0, {p});
        for (u8 op : {O_PNEG, O_PABS, O_BC0, O_BC1})
            b.make(real8, op, 0, 8, 0, {r});
        b.make(real8, O_PACK, 0, 8, 0, {x, y});
        b.make(real4, O_FZERO, 0, 4, 0, {});
        b.make(real8, O_FZERO, 0, 8, 0, {});
        const int low = b.make(word, O_MOVR, 0, 4, 0, {x}), all = b.make(wide, O_MOVR, 0, 8, 0, {p});
        b.make(real4, O_MOVD, 0, 4, 0, {low});
        b.make(real8, O_MOVD, 0, 8, 0, {all});
        b.make(real8, O_PACKI, 0, 8, 0, {low, low});
        // a result is never subnormal, but a part of a pair or a narrowed double can be
        b.make(real8, O_WIDEN, 0, 4, 0, {b.make(real4, O_FBIN, 0, 4, 0, {x, x})});
        b.make(real8, O_WIDEN, 0, 4, 0, {b.make(real4, O_NARROW, 0, 8, 0, {p})});
        const int first = b.make(real4, O_GETPS0, 0, 8, 0, {b.make(real8, O_PNEG, 0, 8, 0, {r})});
        b.make(real4, O_FBIN, 0, 4, 0, {first, first});
        for (u8 cc : {int(C_A), int(C_AE), int(C_B), int(C_BE), int(C_FEQ), int(C_FNE), int(C_P), C_P ^ 1}) {
            b.make(word, O_SETF, cc, 4, 0, {x, y});
            b.make(word, O_SETF, cc, 8, 0, {p, q});
            b.jump(O_BRF, cc, 4, x, y);
            b.jump(O_BRF, cc, 8, p, q);
        }
    };
    everywhere({real4, real4, real4, real8, real8, real8, real8, real8}, rows, fill);

    // the helpers are only for what the processor gets wrong. zeros are common too
    rows = {{0x3fc00000, 0x40400000, 0x3fc00000, 0x3ff8000000000000, 0x4008000000000000, 0x3fc0000040400000, 0x40a00000bf800000,
             0x40a00000bf800000},
            {0xc2f6e979, 0x3dcccccd, 0xc2f6e979, 0xc05edd2f1a9fbe77, 0x3fb999999999999a, 0xc2f6e9793dcccccd, 0x3dcccccdc2f6e979,
             0x3dcccccdc2f6e979},
            {0, 0x3f800000, 0, 0, 0x3ff0000000000000, 0, 0x3f8000003f800000, 0x3f8000003f800000}};
    exactCalls = 0;
    everywhere({real4, real4, real4, real8, real8, real8, real8, real8}, rows, fill);
    check(!exactCalls, std::to_string(exactCalls) + " helper calls for ordinary numbers");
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

struct Access {
    Kind kind;
    u8 size, load, store;
};
constexpr Access accesses[] = {{word, 1, O_LDG, O_STG},  {word, 2, O_LDG, O_STG},  {word, 4, O_LDG, O_STG},
                               {wide, 8, O_LDG, O_STG},  {real4, 4, O_LDG, O_STG}, {real8, 8, O_LDG, O_STG},
                               {real8, 8, O_LDPAIR, O_STPAIR}, {real8, 8, O_LDPAIR, O_STSCP}};
constexpr i64 displacements[] = {0, 4, -0x8000, 0x12345678};
// the place is the input plus the displacement, which can wrap
int baseOf(Bench &b, i64 displacement) {
    if (!displacement)
        return b.in[0];
    const int base = b.code.reg();
    b.code.imm(O_ALU, base, b.in[0], displacement).sub = A_SUB;
    return base;
}
// a resolved range. its low half is the guest address
int pointerOf(Bench &b) {
    const int pointer = b.code.reg(8);
    Op &o = b.code.op(O_RANGE, pointer, b.in[0]);
    o.imm = -8;
    o.sz = 8;
    return pointer;
}

void loads() {
    const auto load = [](Bench &b, const Access &access, u8 op, int base, i64 displacement) {
        const int d = b.code.value(access.kind.fp, access.kind.size);
        Op &o = b.code.op(op, d, base);
        o.imm = displacement;
        o.sz = access.size;
        o.fl = op == O_LDPAIR ? F_CHK : 0;
        b.keep(d);
    };
    everywhere({word}, combine({places}, 999), [&](Bench &b) {
        for (const Access &access : accesses) {
            for (i64 displacement : displacements)
                load(b, access, access.load, baseOf(b, displacement), displacement);
            if (access.load == O_LDG)
                load(b, access, O_LDP, pointerOf(b), 8);
        }
    });
    everywhere({word}, {{0}}, [&](Bench &b) {
        for (u64 at : places)
            for (const Access &access : accesses)
                load(b, access, access.load, -1, i64(at));
    });
}

// every store has a program of its own, so none hides another one
void stores() {
    for (const Access &access : accesses) {
        const Row values = access.store == O_STPAIR ? pairValues : access.store == O_STSCP ? doubles
                                                                 : Row{0x0123456789abcdef, 0xfedcba9876543210};
        std::vector<Row> rows = combine({places, values}, 400);
        for (u64 at : {u64(ram), u64(0xcc008000)}) // every value, both ways
            for (u64 x : values)
                rows.push_back({at, x});
        const auto store = [&](const std::vector<Row> &list, u8 flags, const std::function<void(Bench &, Op &)> &place) {
            everywhere({word, access.kind}, list, [&](Bench &b) {
                Op o{};
                o.code = access.store;
                o.sz = access.size;
                o.fl = flags;
                o.d = o.c = o.e = o.lab = -1;
                o.b = b.in[1];
                place(b, o);
                b.code.ops.push_back(o);
            });
        };
        for (i64 displacement : displacements)
            store(rows, F_CHK, [=](Bench &b, Op &o) {
                o.a = baseOf(b, displacement);
                o.imm = displacement;
            });
        for (u64 at : places)
            store(combine({{0}, values}, 3), F_CHK, [=](Bench &, Op &o) {
                o.a = -1;
                o.imm = i64(at);
            });
        if (access.store != O_STG)
            continue;
        store(combine({flatPlaces, values}, 999), 0, [](Bench &b, Op &o) { o.a = b.in[0]; });
        for (u8 flags : {int(F_HOST), F_HOST | F_PURE}) { // a pointer is a guest address here, null or not
            store(rows, flags, [](Bench &b, Op &o) {
                o.a = b.in[0];
                o.c = pointerOf(b);
                o.args = 8;
            });
            store(rows, flags, [](Bench &b, Op &o) { o.a = b.in[0]; });
        }
        // a value that only goes from one place to another is never swapped
        int v = -1;
        if (access.size > 1)
            everywhere({word, word}, combine({places, places}, 300), [&](Bench &b) {
                v = b.code.value(access.kind.fp, access.kind.size);
                b.code.load(v, b.in[0], 0, access.size);
                b.code.store(b.in[1], 0, v, access.size);
            }, [&](const Program &program) { check(program.copied.at(size_t(v)), "a copy was swapped"); });
    }
    for (u8 size : {1, 2, 4})
        for (u32 v : {0u, 0xffffffffu, 0x12345678u})
            everywhere({word}, combine({places}, 999), [&](Bench &b) { b.code.storeImm(b.in[0], 4, v, size); });
}

// two words in one access, and blocks of registers that only move between the context and memory take the direct way
void savedRegisters() {
    for (int count : {2, 4, 8})
        for (bool load : {true, false})
            everywhere({word}, combine({places}, 999), [&](Bench &b) {
                std::vector<int> list;
                for (int i = 0; i < count; ++i)
                    list.push_back(load ? b.code.reg() : b.code.gpr(24 + i));
                Op &o = b.code.list(load ? O_LDW : O_STW, -1, "", list);
                o.a = b.in[0];
                o.sz = u8(count * 4);
                for (int i = 0; load && i < count; ++i)
                    b.code.gpr(24 + i, list[size_t(i)]);
            }, [=](const Program &program) {
                check(count == 2 || std::any_of(program.made.ops.begin(), program.made.ops.end(), [](const Op &o) {
                          return (o.code == O_LDW || o.code == O_STW) && o.fl & F_CTX;
                      }), "saved registers went through values");
            });
}

// every call under a guard is in a region the unwinder finds
void guardRegions() {
    for (bool pressure : {false, true}) {
        const Obj o = emit(guardedCode(pressure));
        const ArmFrame &frame = o.frames[0];
        check(!o.guards(0).empty() && frame.linked, "guard table");
        int calls = 0;
        for (const Reloc &r : o.rt) {
            if (r.type != BRANCH26 || r.off >= frame.end || r.off < frame.begin)
                continue;
            const u32 place = r.off - frame.begin;
            std::vector<std::pair<u32, u32>> around, wanted; // innermost first
            for (const GuardRegion &region : frame.guards)
                if (place >= region.begin && place < region.end)
                    around.push_back({region.mask, region.offset});
            if (o.names[r.sym] == "g_fast" && !calls++)
                wanted.push_back({innerGuard, 32});
            wanted.push_back({outerGuard, 8});
            check(around == wanted, "guards around a call of " + o.names[r.sym]);
        }
        check(calls == 2, "guarded calls");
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
    check(emit({code}).text.size() > 1 << 20, "size of a long function");
    State start = randomState(12);
    for (const Row &row : {Row{0, 0, ram}, Row{1, 2, ram}, Row{2, 1, ram}, Row{2, 1, 0xcc008000}, Row{2, 0, 0xcc008000}}) {
        std::copy(row.begin(), row.end(), start.in);
        program.compare(start);
    }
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
        const u8 sub = u8(pick(4)), cc = Generator::any<u8>({C_A, C_AE, C_B, C_BE, C_FEQ, C_FNE, C_P, C_P ^ 1});
        const int r = any(reals), n = any(numbers), p = any(pairs);
        switch (pick(22)) {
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
        case 20: { // jumps over one statement
            const int end = code.nlab++;
            const bool doubles = sub & 1;
            Op &o = code.op(O_BRF, -1, doubles ? any(numbers) : any(reals), doubles ? any(numbers) : any(reals));
            o.sub = cc;
            o.sz = doubles ? 8 : 4;
            o.lab = end;
            Generator::statement();
            code.op(O_LABEL).lab = end;
            break;
        }
        case 21: { // words of the device
            const bool load = sub & 1;
            std::vector<int> words;
            for (int i = Generator::any<int>({2, 4, 8}); i > 0; --i)
                words.push_back(load ? code.reg() : value());
            Op &o = code.list(load ? O_LDW : O_STW, -1, "", words);
            o.a = io;
            o.imm = pick(250) * 4;
            o.sz = u8(words.size() * 4);
            if (load)
                code.op(O_MOV, value(), words.back());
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

void run(const std::vector<Code> &functions, Context &context, const std::string &name) {
    call(Image(emit(functions)), name, &context);
}

int main() {
    g_windows = false;
    g_arm64 = true;
#ifdef __APPLE__
    g_macos = true;
#endif
    if (runTests({{"guest memory", mapGuest}}))
        return 1;
    return runTests({{"integers", integers},
                     {"floats", floats},
                     {"loads", loads},
                     {"stores", stores},
                     {"saved registers", savedRegisters},
                     {"call arguments", callArguments},
                     {"state-free calls", stateFreeCalls},
                     {"guards", guards},
                     {"guard regions", guardRegions},
                     {"setjmp entry", setjmpEntry},
                     {"call site slots", siteSlots},
                     {"frames", frames},
                     {"far jumps", farJumps},
                     {"random programs", randomPrograms}}) != 0;
}
