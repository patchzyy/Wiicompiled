// runs the emitted code of every target on this machine and compares it with plain c++
#include "driver.h"
#include "x64.h"
#include "call_programs.h"
#include <array>
#include <cmath>
#ifndef _WIN32
#include <signal.h>
#endif
#include <immintrin.h>

namespace {
constexpr u64 flat = 1ull << 44;
constexpr u32 top = 0xfffff000;

struct Write {
    u32 address;
    u64 value;
    bool range = false; // by the helpers for a range without a pointer
    bool operator==(const Write &) const = default;
};
std::vector<Write> writes; // what reached the slow store helpers
int helperCalls = 0;

__attribute__((target("fma"))) float fused(float a, float c, float b) {
    return _mm_cvtss_f32(_mm_fmadd_ss(_mm_set_ss(a), _mm_set_ss(c), _mm_set_ss(b)));
}
bool hostFma() { return __builtin_cpu_supports("fma"); }
bool hostV3() {
    static const bool supported = driver::host_v3();
    return supported;
}
float madd(float a, float c, float b) { return hostFma() ? fused(a, c, b) : std::fma(a, c, b); }
} // namespace

// ---- helpers behind wrappers.S, with plain arithmetic in place of the guest rules
#define FLOAT2(name, type, result, expression)                                                                         \
    SYSV result fgc_##name(type a, type b) {                                                                           \
        ++helperCalls;                                                                                                 \
        return result(expression);                                                                                     \
    }
FLOAT2(adds, float, float, a + b)
FLOAT2(subs, float, float, a - b)
FLOAT2(muls, float, float, a *b)
FLOAT2(divs, float, float, a / b)
FLOAT2(addd, double, double, a + b)
FLOAT2(subd, double, double, a - b)
FLOAT2(muld, double, double, a *b)
FLOAT2(divd, double, double, a / b)
FLOAT2(addr, double, float, a + b)
FLOAT2(subr, double, float, a - b)
FLOAT2(mulr, double, float, a *b)
FLOAT2(divr, double, float, a / b)
FLOAT2(padd, __m128, __m128, _mm_add_ps(a, b))
FLOAT2(psub, __m128, __m128, _mm_sub_ps(a, b))
FLOAT2(pmul, __m128, __m128, _mm_mul_ps(a, b))
FLOAT2(pdiv, __m128, __m128, _mm_div_ps(a, b))
#define FLOAT3(name, sign, result)                                                                                     \
    SYSV float fgc_##name(float a, float c, float b) {                                                                 \
        ++helperCalls;                                                                                                 \
        return result madd(a, c, sign b);                                                                              \
    }
FLOAT3(fmas, +, +)
FLOAT3(fmss, -, +)
FLOAT3(fnmas, +, -)
FLOAT3(fnmss, -, -)
static __m128 pairMadd(__m128 a, __m128 c, __m128 b, float sign) {
    ++helperCalls;
    alignas(16) float x[4], y[4], z[4];
    _mm_store_ps(x, a);
    _mm_store_ps(y, c);
    _mm_store_ps(z, b);
    return _mm_setr_ps(madd(x[0], y[0], sign * z[0]), madd(x[1], y[1], sign * z[1]), 0, 0);
}
SYSV __m128 fgc_pmadd(__m128 a, __m128 c, __m128 b) { return pairMadd(a, c, b, 1); }
SYSV __m128 fgc_pmsub(__m128 a, __m128 c, __m128 b) { return pairMadd(a, c, b, -1); }
SYSV double fgc_widen(float a) { return ++helperCalls, double(a); }
SYSV float fgc_forces(double a) { return ++helperCalls, float(a); }
SYSV double fgc_f25(double a) { return ++helperCalls, a; }
SYSV float fgc_narrow(double a) { return ++helperCalls, float(a); }
SYSV u32 fgc_cvs(double) { return ++helperCalls, 0x12345678; }
SYSV void fgc_w8(u32 a, u32 v) { writes.push_back({a, u8(v)}); }
SYSV void fgc_w16(u32 a, u32 v) { writes.push_back({a, u16(v)}); }
SYSV void fgc_w32(u32 a, u32 v) { writes.push_back({a, v}); }
SYSV void fgc_w64(u32 a, u64 v) { writes.push_back({a, v}); }
SYSV void fgc_m8(u32 a, u32 v) { writes.push_back({a, u8(v), true}); }
SYSV void fgc_m16(u32 a, u32 v) { writes.push_back({a, u16(v), true}); }
SYSV void fgc_m32(u32 a, u32 v) { writes.push_back({a, v, true}); }
SYSV void fgc_m64(u32 a, u64 v) { writes.push_back({a, v, true}); }
SYSV double fgc_psql(u32 a) { return ++helperCalls, value<double>(a); }
SYSV void fgc_psqst(u32 a, double v) { writes.push_back({a, raw(v)}); }
SYSV void fgc_psqscp(u32 a, double v) { writes.push_back({a, raw(v)}); }

using Entry = void(SYSV_ABI *)(void *);
extern "C" void entered() { throw std::runtime_error("win64 entry"); }
#define WRAPPERS(X)                                                                                                    \
    X(adds) X(subs) X(muls) X(divs) X(addd) X(subd) X(muld) X(divd) X(addr) X(subr) X(mulr) X(divr) X(fmas) X(fmss)    \
    X(fnmas) X(fnmss) X(padd) X(psub) X(pmul) X(pdiv) X(pmadd) X(pmsub) X(widen) X(forces) X(f25) X(narrow) X(cvs)     \
    X(w8) X(w16) X(w32) X(w64) X(m8) X(m16) X(m32) X(m64) X(psql) X(psqst) X(psqscp)
#define DECLARE(name) extern "C" void fgs_##name();
WRAPPERS(DECLARE)

const std::map<std::string, const void *> &externals() {
#define ENTRY(name) {"fgs_" #name, reinterpret_cast<const void *>(&fgs_##name)},
    static const std::map<std::string, const void *> table{
        WRAPPERS(ENTRY){"fg_enter", reinterpret_cast<const void *>(&entered)}, CALL_FUNCTIONS};
    return table;
}
Bytes farJump(const void *to) {
    Bytes jump{0xff, 0x25, 0, 0, 0, 0};
    append_value(jump, u64(to));
    return jump;
}
// the compiler already uses most registers in these functions
void trash() {}
Pressure pressed(Code &code, bool on) { return {code, 16, on ? 16 : 0, on ? 16 : 0, 3}; }
void relocate(const Reloc &r, u8 *at, u64 to) {
    check(r.type == REL32, "text relocation");
    int32_t distance;
    std::memcpy(&distance, at, 4);
    distance += int32_t(to - (u64(at) + 4));
    std::memcpy(at, &distance, 4);
}

namespace {
u8 *host(u32 address) { return reinterpret_cast<u8 *>(flat + address); }

void mapGuest() {
    constexpr u64 guard = 0x10000, size = (1ull << 32) + 2 * guard;
    auto *base = reinterpret_cast<u8 *>(flat - guard);
    const std::pair<u8 *, size_t> open[] = {{host(ram), 2 * page}, {host(top), page}};
#ifdef _WIN32
    check(VirtualAlloc(base, size, MEM_RESERVE, PAGE_NOACCESS) == base, "guest space");
    for (auto [at, bytes] : open)
        check(VirtualAlloc(at, bytes, MEM_COMMIT, PAGE_READWRITE), "guest page");
#else
    check(mmap(base, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0) == base,
          "guest space");
    for (auto [at, bytes] : open)
        check(!mprotect(at, bytes, PROT_READ | PROT_WRITE), "guest page");
#endif
}

// the second page of ram can be held, like the runtime does. the first access opens it
constexpr u32 second = ram + u32(page);
int faults = 0;
u64 faultAt = 0;
u8 seen[32]; // the end of the first page at that moment

void holdSecond(bool held) {
#ifdef _WIN32
    DWORD old;
    check(VirtualProtect(host(second), page, held ? PAGE_NOACCESS : PAGE_READWRITE, &old), "page protection");
#else
    check(!mprotect(host(second), page, held ? PROT_NONE : PROT_READ | PROT_WRITE), "page protection");
#endif
}
bool openSecond(u64 address) {
    if (address - u64(host(second)) >= page)
        return false;
    ++faults;
    faultAt = address;
    std::memcpy(seen, host(second - 32), sizeof seen);
    std::memset(host(second - 32), 0x99, sizeof seen);
    holdSecond(false);
    return true;
}
#ifdef _WIN32
LONG CALLBACK onFault(EXCEPTION_POINTERS *info) {
    const auto &record = *info->ExceptionRecord;
    return record.ExceptionCode == EXCEPTION_ACCESS_VIOLATION && openSecond(record.ExceptionInformation[1])
               ? EXCEPTION_CONTINUE_EXECUTION
               : EXCEPTION_CONTINUE_SEARCH;
}
void handleFaults() { check(AddVectoredExceptionHandler(1, onFault), "fault handler"); }
#else
void onFault(int, siginfo_t *info, void *) {
    if (!openSecond(u64(info->si_addr)))
        signal(SIGSEGV, SIG_DFL);
}
void handleFaults() {
    struct sigaction action{};
    action.sa_sigaction = onFault;
    action.sa_flags = SA_SIGINFO;
    check(!sigaction(SIGSEGV, &action, nullptr), "fault handler");
}
#endif

std::string target() { return std::string(g_windows ? "windows" : "linux") + (g_v3 ? " v3" : " v2"); }

template <void (*test)()> void everyTarget() {
    std::string failures;
    for (bool windows : {true, false})
        for (bool v3 : {false, true}) {
            if (v3 && !hostV3())
                continue;
            g_windows = windows;
            g_v3 = v3;
            try {
                test();
            } catch (const Bail &bail) {
                failures += "\n  " + target() + ": " + bail.why;
            } catch (const std::exception &error) {
                failures += "\n  " + target() + ": " + error.what();
            }
        }
    check(failures.empty(), failures);
}

Obj emit(std::vector<Code> functions) {
    Obj o;
    for (Code &function : functions)
        Back(function, o).run();
    u32 last = 0;
    for (auto [first, ret] : o.epilogues) {
        check(first >= last && ret > first, "epilogue order");
        check(o.text.at(ret) == 0xc3 || o.text.at(ret) == 0xe9, "epilogue end");
        last = ret;
    }
    return o;
}
void execute(const Obj &o, Context &context, const std::string &name = "f") {
    writes.clear();
    helperCalls = 0;
    Entry(Image(o).entry(g_windows ? name + "_sysv" : name))(&context);
}
void execute(const Code &code, Context &context) { execute(emit({code}), context); }
} // namespace
void run(const std::vector<Code> &functions, Context &context, const std::string &name) {
    execute(emit(functions), context, name);
}
namespace {

// ---- random integer programs against an interpreter
struct Pages : Interpreter {
    std::vector<u8> &memory; // ram pages
    Pages(const Code &program, Context &registers, std::vector<u8> &bytes)
        : Interpreter(program, &registers, flat), memory(bytes) {}

    static u32 swap(u32 x, int size) {
        return size == 1 ? u8(x) : size == 2 ? __builtin_bswap16(u16(x)) : __builtin_bswap32(x);
    }
    u64 read(const Op &o, u32 address) override {
        u32 x = 0;
        std::memcpy(&x, &memory.at(address - ram), o.sz);
        return swap(x, o.sz);
    }
    void write(const Op &o, u32 address, u64 v) override {
        const u32 x = swap(u32(v), o.sz);
        std::memcpy(&memory.at(address - ram), &x, o.sz);
    }
    void other(const Op &o) override {
        if (o.code != O_LDW && o.code != O_STW)
            return Interpreter::other(o);
        Op one = o;
        one.sz = 4;
        for (int i = 0; i < o.nargs; ++i) {
            const int value = code.args[size_t(o.args + i)];
            const u32 at = address(o) + u32(i) * 4;
            if (o.code == O_LDW)
                set(value, read(one, at));
            else
                write(one, at, v[size_t(value)]);
        }
    }
};

void randomPrograms() {
    std::mt19937 random(1);
    for (u32 seed = 1; seed <= 1500; ++seed) {
        const int count = 4 + int(seed % 24);
        const Code code = Generator(seed).make(count);
        Context start;
        for (u32 &x : start.gpr)
            x = random() % 4 ? random() : random() % 3 - 1;
        std::vector<u8> before(2 * page), after;
        for (u8 &x : before)
            x = u8(random());
        Context expected = start, actual = start;
        after = before;
        Pages(code, expected, after).run();
        std::memcpy(host(ram), before.data(), before.size());
        execute(code, actual);
        const std::string where = "program " + std::to_string(seed);
        for (int i = 0; i < 32; ++i)
            check(actual.gpr[i] == expected.gpr[i], where + " register " + std::to_string(i));
        check(!std::memcmp(host(ram), after.data(), after.size()), where + " memory");
        check(writes.empty(), where + " slow store");
    }
}

// ---- floating point
std::vector<double> numbers(bool single) {
    std::vector<double> list{0.0, -0.0, 1.0, -1.0, 1.5, 3.0, 0x1p-126, 0x1p-127, 0x1p-149, 0x1p-75, 0x1.fffffep127,
                             0x1.000002p0, 0x1.fffffep0, 0x1p24, 0x1p-24, INFINITY, -INFINITY, NAN};
    std::mt19937_64 random(2);
    for (int i = 0; i < 40; ++i) {
        const u64 bits = random();
        list.push_back(single ? double(value<float>(u32(bits))) : value<double>(bits));
        list.push_back(double(float(1.0 + double(bits >> 40) * 0x1p-24)));
    }
    if (!single)
        for (double x : {0x1p-1022, 0x1p-1060, 0x1.000001p0, 0x1.0000010000001p0, 0x1p1000})
            list.push_back(x);
    return list;
}

void scalarArithmetic() {
    for (bool pressure : {false, true})
        for (int form = 0; form < 3; ++form) // single, double, double rounded to single
            for (int sub = 0; sub < 4; ++sub) {
                const u8 in = form ? 8 : 4, out = form == 1 ? 8 : 4;
                Code code;
                const int a = code.loadFpr(1, in), c = code.loadFpr(2, in);
                Pressure values = pressed(code, pressure);
                const int d = code.real(out);
                Op &o = code.op(O_FBIN, d, a, c);
                o.sub = u8(sub);
                o.sz = in;
                o.fl = form == 2 ? F_MIN : 0;
                code.fpr(0, d);
                values.release();
                code.fpr(3, a);
                code.finish();
                const Obj object = emit({code});
                const auto list = numbers(!form);
                for (double x : list)
                    for (double y : list) {
                        Context context;
                        context.fpr[1] = form ? x : value<double>(raw(float(x)));
                        context.fpr[2] = form ? y : value<double>(raw(float(y)));
                        execute(object, context);
                        auto apply = [&](auto p, auto q) { return sub == 0 ? p + q : sub == 1 ? p - q : sub == 2 ? p * q : p / q; };
                        bool special;
                        if (form == 1) {
                            const double want = apply(x, y);
                            check(same(context.fpr[0], want), "double arithmetic");
                            special = std::isnan(want);
                        } else {
                            const float want = form ? float(apply(x, y)) : apply(float(x), float(y));
                            check(same(value<float>(raw(context.fpr[0])), want), "single arithmetic");
                            special = std::isnan(want) || (form && std::fabs(want) == 0x1p-126f);
                        }
                        check(!special || helperCalls == 1, "special result without its helper");
                    }
            }
}

void fusedArithmetic() {
    if (!hostFma()) {
        std::puts("fused results skipped, this cpu can not check them");
        return;
    }
    const auto list = numbers(true);
    for (bool pressure : {false, true})
        for (int form = 0; form < 4; ++form) {
            const bool subtract = form & 1, negate = form & 2;
            Code single, pair;
            {
                const int a = single.loadFpr(1, 4), c = single.loadFpr(2, 4), b = single.loadFpr(3, 4);
                Pressure values = pressed(single, pressure);
                const int d = single.real(4);
                single.op(O_FMAS, d, a, c, b).fl = u8((subtract ? F_SUBT : 0) | (negate ? F_NEG : 0));
                single.fpr(0, d);
                values.release();
                single.finish();
            }
            {
                const int a = pair.fpr(1), c = pair.fpr(2), b = pair.fpr(3);
                Pressure values = pressed(pair, pressure);
                const int d = pair.real();
                pair.op(O_PFMA, d, a, c, b).fl = subtract ? F_SUBT : 0;
                pair.fpr(0, d);
                values.release();
                pair.finish();
            }
            const Obj singleCode = emit({single}), pairCode = emit({pair});
            auto want = [&](float a, float c, float b) { return fused(a, c, subtract ? -b : b); };
            std::mt19937 random(3);
            for (int i = 0; i < 20000; ++i) {
                float x[2][3];
                for (auto &lane : x)
                    for (float &n : lane)
                        n = float(list[random() % list.size()]);
                if (i % 3 == 0) // sums next to a midpoint of two singles
                    x[0][2] = x[0][0] * x[0][1] * std::ldexp(1.0f, int(random() % 50) - 25);
                Context context;
                for (int k = 0; k < 3; ++k)
                    context.fpr[k + 1] = value<double>(raw(x[0][k]));
                execute(singleCode, context);
                const float exact = want(x[0][0], x[0][1], x[0][2]);
                check(same(value<float>(raw(context.fpr[0])), negate ? -exact : exact), "fused single");
                if (negate)
                    continue;
                for (int k = 0; k < 3; ++k)
                    context.fpr[k + 1] = value<double>(raw(x[0][k]) | raw(x[1][k]) << 32);
                execute(pairCode, context);
                for (int lane = 0; lane < 2; ++lane)
                    check(same(value<float>(raw(context.fpr[0]) >> (32 * lane)), want(x[lane][0], x[lane][1], x[lane][2])),
                          "fused pair");
            }
        }
}

void pairsAndConversions() {
    const float a0 = 1.5f, a1 = -2.25f, c0 = 3.0f, c1 = 0.5f;
    auto pack = [](float low, float high) { return value<double>(raw(low) | raw(high) << 32); };
    for (bool pressure : {false, true}) {
        struct Case {
            u8 code, sub;
            double want;
        };
        for (const Case &t : {Case{O_PBIN, 0, pack(a0 + c0, a1 + c1)}, Case{O_PBIN, 1, pack(a0 - c0, a1 - c1)},
                              Case{O_PBIN, 2, pack(a0 * c0, a1 * c1)}, Case{O_PBIN, 3, pack(a0 / c0, a1 / c1)},
                              Case{O_PACK, 0, pack(c0, a0)}, Case{O_MERGE, 3, pack(c0, a0)}, Case{O_MERGE, 1, pack(c0, a1)},
                              Case{O_MERGE, 2, pack(c1, a0)}, Case{O_MERGE, 0, pack(c1, a1)},
                              Case{O_BC0, 0, pack(a1, a1)}, Case{O_BC1, 0, pack(a0, a0)}, Case{O_PNEG, 0, pack(-a0, -a1)},
                              Case{O_PABS, 0, pack(a0, -a1)}}) {
            const bool two = t.code == O_PBIN || t.code == O_PACK || t.code == O_MERGE;
            for (int alias = 0; alias < 3; ++alias) { // the result also replaces one of the inputs
                Code code;
                const int a = code.fpr(1), c = code.fpr(2);
                Pressure values = pressed(code, pressure);
                const int d = alias == 0 ? code.real() : alias == 1 ? a : c;
                code.op(t.code, d, a, two ? c : -1).sub = t.sub;
                code.fpr(0, d);
                values.release();
                code.finish();
                Context context;
                context.fpr[1] = pack(a0, a1);
                context.fpr[2] = pack(c0, c1);
                execute(code, context);
                check(raw(context.fpr[0]) == raw(t.want), "pair op " + std::to_string(t.code) + "." + std::to_string(t.sub));
            }
        }
        for (double x : numbers(false)) {
            Code code;
            const int a = code.fpr(1);
            Pressure values = pressed(code, pressure);
            const int f25 = code.real(), narrow = code.real(4), forced = code.real(4), bits = code.reg(), wide = code.reg(8),
                      back = code.real(), word = code.reg();
            code.op(O_F25, f25, a);
            code.op(O_NARROW, narrow, a);
            code.op(O_FORCES, forced, a);
            code.op(O_CVS, bits, a);
            code.op(O_MOVR, wide, a).sz = 8;
            code.op(O_MOVD, back, wide).sz = 8;
            code.op(O_MOVR, word, narrow);
            code.fpr(2, f25);
            code.fpr(3, narrow);
            code.fpr(4, forced);
            code.fpr(5, back);
            code.gpr(0, bits);
            code.gpr(1, word);
            values.release();
            code.finish();
            Context context;
            context.fpr[1] = x;
            execute(code, context);
            const u64 n = raw(x);
            const int exponent = n >> 52 & 0x7ff;
            const bool odd = exponent == 0x7ff || (!exponent && n << 1);
            check(same(context.fpr[2], odd ? x : value<double>((n + (1 << 27)) & ~0xfffffffull)), "25 bit rounding");
            check(same(value<float>(raw(context.fpr[3])), float(x)), "narrowing");
            check(same(value<float>(raw(context.fpr[4])), float(x)), "single rounding");
            check(raw(context.fpr[5]) == n, "bit moves");
            check(context.gpr[1] == u32(raw(context.fpr[3])), "word move");
            const bool tiny = exponent >= 874 && exponent <= 896;
            check(context.gpr[0] == (tiny ? 0x12345678 : u32(n >> 32 & 0xc0000000) | u32(n >> 29 & 0x3fffffff)), "store format");
        }
    }
}

// ---- guest memory
void slowStores() {
    for (bool pressure : {false, true})
        for (u32 base : {ram, 0xcc000000u, 0xcdffffc8u}) { // both ends of the registers
            Code code;
            const int p = code.gpr(0), v = code.gpr(1), x = code.fpr(1), y = code.loadFpr(2, 4), from = code.gpr(2);
            Pressure values = pressed(code, pressure);
            const int copied = code.reg(), copiedReal = code.real(); // these stay in guest order
            code.load(copied, from, 0, 2);
            code.load(copiedReal, from, 0, 8);
            code.store(p, 0, v, 4);
            code.store(p, 4, v, 2);
            code.store(p, 6, v, 1);
            code.storeImm(p, 8, 0xa1b2c3d4, 4);
            code.store(p, 16, x, 8);
            code.store(p, 24, y, 4);
            code.store(p, 28, copied, 2);
            code.op(O_STPAIR, -1, p, x).imm = 32;
            code.op(O_STSCP, -1, p, x).imm = 40;
            code.ops.back().fl = F_CHK;
            code.store(p, 48, copiedReal, 8);
            values.release();
            code.finish();
            std::memset(host(ram), 0xee, page);
            for (u32 i = 0; i < 8; ++i)
                *host(ram + 0x800 + i) = u8(0x12 + i * 0x22);
            Context context;
            context.gpr[0] = base;
            context.gpr[1] = 0x01020384;
            context.gpr[2] = ram + 0x800;
            context.fpr[1] = -3.0;
            context.fpr[2] = value<double>(raw(1.5f));
            execute(code, context);
            const u64 d = raw(-3.0), s = raw(-3.0f);
            const std::vector<Write> all{{base, 0x01020384},       {base + 4, 0x0384}, {base + 6, 0x84},
                                         {base + 8, 0xa1b2c3d4},   {base + 16, d},     {base + 24, raw(1.5f)},
                                         {base + 28, 0x1234},      {base + 32, d},     {base + 40, d},
                                         {base + 48, 0x123456789abcde00}};
            static constexpr int sizes[] = {4, 2, 1, 4, 8, 4, 2, 8, 8, 8};
            check(writes == (base == ram ? std::vector<Write>{} : all), "slow stores");
            for (size_t i = 0; base == ram && i < all.size(); ++i) {
                u64 stored = 0;
                for (int k = 0; k < sizes[i]; ++k)
                    stored = stored << 8 | *host(all[i].address + u32(k));
                check(stored == (i == 8 ? s | s << 32 : all[i].value), "stored value " + std::to_string(i));
            }
        }
}

// without a pointer the runtime gets every store, also where there is no memory. a flat one would fault here
void refusedRanges() {
    enum { Never, Missing, Resolved }; // known when it is compiled, only when it runs, or for this address
    for (bool pressure : {false, true})
        for (int kind : {Never, Missing, Resolved})
            for (u32 base : {0xfffffff0u, 0xcc008000u, ram}) {
                if (kind == Resolved && base == ram)
                    continue;
                Code code;
                const int p = code.gpr(0), v = code.gpr(1), h = code.reg(8);
                const int x = code.fpr(1), y = code.loadFpr(2, 4), from = code.gpr(2), copied = code.reg();
                Pressure values = pressed(code, pressure);
                if (kind == Resolved) {
                    Op &range = code.op(O_RANGE, h, p);
                    range.imm = -16;
                    range.lab = 64;
                    range.sz = 8;
                } else
                    code.op(O_MOVI, h).sz = 8;
                code.load(copied, from, 0, 2); // stays in guest order
                // the last one is alone, the others can share a check
                const std::vector<std::pair<int, u8>> stores{{v, 4}, {v, 2}, {v, 1}, {-1, 4}, {x, 8}, {y, 4}, {copied, 2}, {v, 4}};
                for (size_t i = 0; i < stores.size(); ++i) {
                    const auto [stored, size] = stores[i];
                    const i64 at = i64(i) * 8 - 16;
                    if (i + 1 == stores.size()) {
                        const int again = code.nlab++;
                        code.op(O_JMP).lab = again;
                        code.op(O_LABEL).lab = again;
                    }
                    Op &o = stored < 0 ? code.storeImm(p, at, 0xa1b2c3d4, size, F_HOST) : code.store(p, at, stored, size, F_HOST);
                    o.c = kind == Never ? -1 : h;
                    o.args = int(i) * 8;
                }
                code.gpr(3, v);
                code.fpr(3, x);
                values.release();
                code.finish();
                std::memset(host(ram), 0xee, page);
                *host(ram + 0x800) = 0x12;
                *host(ram + 0x801) = 0x34;
                Context context;
                context.gpr[0] = base;
                context.gpr[1] = 0x01020384;
                context.gpr[2] = ram + 0x800;
                context.fpr[1] = -3.0;
                context.fpr[2] = value<double>(raw(1.5f));
                for (u32 i = 16; i < 32; ++i) {
                    context.gpr[i] = i * 0x01010101;
                    context.fpr[i] = i + 0.25;
                }
                execute(code, context);
                const u64 want[] = {0x01020384, 0x0384, 0x84, 0xa1b2c3d4, raw(-3.0), raw(1.5f), 0x1234, 0x01020384};
                check(writes.size() == std::size(want), "stores without a pointer");
                for (u32 i = 0; i < writes.size(); ++i)
                    check(writes[i] == Write{base + i * 8 - 16, want[i], true}, "store " + std::to_string(i) + " without a pointer");
                check(context.gpr[3] == 0x01020384 && context.fpr[3] == -3.0, "values after a store without a pointer");
                for (u32 i = 16; i < 32; ++i)
                    check(context.gpr[i] == i * 0x01010101 && context.fpr[i] == i + 0.25, "registers around such a store");
                for (u32 i = 0; i < 0x800; ++i)
                    check(*host(ram + i) == 0xee, "store went to memory as well");
            }
}

// ---- runs of neighbouring stores
struct Trap {
    int count;
    i64 at; // from the start of the held page
    std::array<u8, 32> before; // the end of the page in front of it at that moment
    std::array<u8, 64> front; // and in the end
    std::array<u8, 96> after; // what the held page has then
};
template <class G> Trap trapped(G stores) {
    for (u32 i = 0; i < 160; ++i)
        *host(second - 64 + i) = u8(i * 5 + 3);
    faults = 0;
    faultAt = 0;
    std::memset(seen, 0, sizeof seen);
    holdSecond(true);
    stores();
    holdSecond(false);
    Trap trap{faults, faults ? i64(faultAt - u64(host(second))) : -1, {}, {}, {}};
    std::memcpy(trap.before.data(), seen, sizeof seen);
    std::memcpy(trap.front.data(), host(second - 64), trap.front.size());
    std::memcpy(trap.after.data(), host(second), trap.after.size());
    return trap;
}

struct Store {
    int at, size;
    bool fixed; // a constant, not the register
    u32 value;
};
std::vector<Store> rising(int count, int size, bool fixed = false) {
    std::vector<Store> run;
    for (int i = 0; i < count; ++i)
        run.push_back({i * size, size, fixed, 0x0102f384});
    return run;
}

// the handler of a held page sees the first address and what was stored before it. merged stores may not change
// either, compared with the same stores one by one
void runs() {
    constexpr int None = -1, Run = Back::Fill::Run, Join = Back::Fill::Join, Vector = Back::Fill::Vector;
    struct Case {
        std::vector<Store> stores;
        int way, known; // how they merge behind a pointer, and at a known address inside one page
        bool real = false;
    };
    std::vector<Case> cases{{rising(17, 4), Vector, Vector, true}, {rising(4, 1), None, Join}, {rising(8, 4, true), None, Vector}};
    for (int size : {1, 2, 4}) {
        cases.push_back({rising(17, size), Vector, Vector});
        cases.push_back({rising(9, size, true), Vector, size == 1 ? Join : Vector});
        if (size > 1)
            cases.push_back({rising(5, size), Run, Vector});
    }
    std::vector<Store> falling = rising(9, 4), overlapping = rising(11, 4), widths;
    std::reverse(falling.begin(), falling.end());
    cases.push_back({falling, None, None});
    overlapping.insert(overlapping.begin() + 2, {6, 4, true, 0x0102f384}); // on both of its neighbours
    cases.push_back({overlapping, Vector, Vector});
    int bytes = 0;
    for (int size : {4, 4, 2, 1, 1, 4, 2, 2, 1, 1, 4}) { // the same bytes from stores of several widths
        widths.push_back({bytes, size, true, 0x55555555});
        bytes += size;
    }
    cases.push_back({widths, Vector, Vector});

    enum { Guest, Range, Known };
    for (size_t number = 0; number < cases.size(); ++number)
        for (int base : {Guest, Range, Known}) {
            const Case &run = cases[number];
            const std::vector<Store> &stores = run.stores;
            const int step = std::max(stores[0].size / 2, 1); // half a store, so one of them can be on both pages
            int length = 0;
            for (const Store &store : stores)
                length = std::max(length, store.at + store.size);
            // inside the held page, and then from every place in front of it
            for (int front = -24; front < length; front = front < 0 ? step : front + step) {
                const u32 start = second - u32(front);
                Code code;
                const int p = base == Known ? -1 : code.gpr(0), h = base == Range ? code.reg(8) : -1;
                const int v = run.real ? code.loadFpr(0, 4) : code.gpr(1);
                if (h >= 0)
                    code.op(O_RANGE, h, p).lab = length;
                for (const Store &store : stores) {
                    const i64 to = store.at + (base == Known ? i64(start) : 0);
                    const u8 size = u8(store.size), flags = base == Range ? F_HOST : base == Guest ? F_CHK : 0;
                    Op &o = store.fixed ? code.storeImm(p, to, store.value, size, flags) : code.store(p, to, v, size, flags);
                    if (base == Range) {
                        o.c = h;
                        o.args = store.at;
                    }
                }
                code.finish();
                const std::string where = "run " + std::to_string(number) + " base " + std::to_string(base) + " from -" +
                                          std::to_string(front);
                Code planned = code; // the writer changes what it gets
                Obj unused;
                Back back(planned, unused);
                back.run();
                const int want = base == Known ? run.known : base == Guest && !g_windows ? None : run.way;
                if (base != Known || front < 0)
                    check(want == None ? back.fills.empty() : back.fills.size() == 1 && back.fills[0].way == want,
                          where + ": way to store");

                Context context;
                context.gpr[0] = start;
                context.gpr[1] = 0xc1b2a394;
                context.fpr[0] = value<double>(raw(-1.1f));
                const u32 word = run.real ? u32(raw(-1.1f)) : context.gpr[1];
                const Trap guest = trapped([&] {
                    for (const Store &store : stores) {
                        u8 *const to = host(start + u32(store.at));
                        const u32 stored = store.fixed ? store.value : word;
                        if (store.size == 1)
                            *static_cast<volatile u8 *>(to) = u8(stored);
                        else if (store.size == 2)
                            *reinterpret_cast<volatile u16 *>(to) = __builtin_bswap16(u16(stored));
                        else
                            *reinterpret_cast<volatile u32 *>(to) = __builtin_bswap32(stored);
                    }
                });
                const Trap emitted = trapped([&] { execute(code, context); });
                check(guest.count == 1 && emitted.count == 1 && writes.empty(), where + ": faults");
                check(emitted.at == guest.at && emitted.before == guest.before, where + ": what the handler sees");
                check(emitted.after == guest.after, where + ": stored bytes");
            }
        }

    // a load in the middle may only see the stores in front of it
    Code code;
    const int p = code.gpr(0), d = code.reg();
    for (int i = 0; i < 12; ++i) {
        if (i == 10)
            code.load(d, p, 40, 4);
        code.storeImm(p, i * 4, 0, 4);
    }
    code.gpr(1, d);
    code.finish();
    std::memset(host(ram), 0x11, 48);
    Context context;
    context.gpr[0] = ram;
    execute(code, context);
    check(context.gpr[1] == 0x11111111 && *host(ram + 43) == 0, "load between stores");
}

// only a pair that fits below the end of the guest space is accessed directly, whatever lies behind it. a shared check
// may not let one through either
void pairsAtTheEnd() {
    constexpr u64 bits = 0x3fc0000040200000u, swapped = __builtin_bswap64(bits); // 1.5 and 2.5
    constexpr i64 places[] = {0, -8, -16};
    for (u8 operation : {O_LDPAIR, O_STPAIR, O_STSCP})
        for (int form = 0; form < 4; ++form) {
            const bool shared = form & 1, pressure = form & 2, load = operation == O_LDPAIR;
            const int count = shared ? 3 : 1;
            Code code;
            const int p = code.gpr(0), v = code.fpr(1), word = code.gpr(1);
            Pressure values = pressed(code, pressure);
            if (shared)
                code.store(p, -24, word, 4); // the device check alone would do for this one
            for (int i = count; i-- > 0;) {
                const int loaded = load ? code.real() : -1;
                Op &o = code.op(operation, loaded, p, load ? -1 : v);
                o.imm = places[i];
                o.fl = F_CHK;
                if (load)
                    code.fpr(4 + i, loaded);
            }
            values.release();
            code.finish();
            const Obj object = emit({code});
            // the last byte of the first one is a device register
            for (u32 base : {0xcbfffff9u, ram + 64, 0xfffffff7u, 0xfffffff8u, 0xfffffff9u, 0xfffffffcu, 0xffffffffu}) {
                const bool device = base < 0xfffffff0u && base != ram + 64, crosses = device || base > 0xfffffff8u;
                if (device && shared)
                    continue;
                const std::string where = " of operation " + std::to_string(operation) + " at " + std::to_string(base);
                if (!device)
                    std::memset(host(base - 24), 0, crosses ? 24 : 32);
                Context context;
                context.gpr[0] = base;
                context.gpr[1] = 0x01020304;
                context.fpr[1] = operation == O_STSCP ? 1.5 : value<double>(bits);
                const u64 stored = operation == O_STSCP ? __builtin_bswap64(0x3fc000003fc00000u) : swapped;
                for (int i = crosses; load && i < count; ++i)
                    std::memcpy(host(base + u32(places[i])), &swapped, sizeof swapped);
                execute(object, context);
                check(!shared || (*host(base - 24) == 1 && *host(base - 21) == 4), "store next to pairs" + where);
                for (int i = 0; i < count; ++i) {
                    const bool slow = crosses && !i;
                    if (load)
                        check(raw(context.fpr[4 + i]) == (slow ? base : bits), "pair" + where);
                    else if (!slow)
                        check(!std::memcmp(host(base + u32(places[i])), &stored, sizeof stored), "pair" + where);
                }
                check(load ? helperCalls == crosses
                           : writes == (crosses ? std::vector<Write>{{base, raw(context.fpr[1])}} : std::vector<Write>{}),
                      "helper for a pair" + where);
            }
        }
}

// restores are volatile in the c++: the upper one comes first and stays when nothing needs its value
void volatileRestores() {
    for (bool onHost : {false, true})
        for (int kept = 0; kept < 4; ++kept) { // bit 0 = the lower one, bit 1 = the upper one
            Code code;
            const int p = code.gpr(0);
            int at = p;
            if (onHost) {
                at = code.reg(8);
                code.op(O_RANGE, at, p).lab = 24;
            }
            for (int upper : {1, 0}) {
                const int v = code.real();
                Op &o = code.op(onHost ? O_LDP : O_LDG, v, at);
                o.imm = upper * 16;
                o.sz = 8;
                code.op(O_WIT, -1, v);
                if (kept >> upper & 1)
                    code.fpr(1 + upper, v);
            }
            code.finish();
            for (u32 i = 0; i < 24; ++i)
                *host(second - 16 + i) = u8(i);
            Context context;
            context.gpr[0] = second - 16;
            faults = 0;
            holdSecond(true);
            execute(code, context);
            holdSecond(false);
            const std::string where = std::string(onHost ? " host " : " guest ") + std::to_string(kept);
            check(faults == 1 && faultAt == u64(host(second)), "upper restore is gone" + where);
            // the handler changes the page in front, so the lower one has to come later
            check(raw(context.fpr[1]) == (kept & 1 ? 0x9999999999999999u : 0), "lower restore" + where);
            check(raw(context.fpr[2]) == (kept & 2 ? 0x1011121314151617u : 0), "upper restore" + where);
        }
}

std::vector<Op> lowered(Code code) {
    Obj object;
    Back(code, object).run();
    return code.ops;
}
int countWords(const Code &code, u8 flags) {
    int count = 0;
    for (const Op &o : lowered(code))
        count += (o.code == O_LDW || o.code == O_STW) && (o.fl & flags) == flags;
    return count;
}

void savedRegisters() {
    // every place around the end of a page, while the second page is held. the handler also changes the first one,
    // so a block that is repeated, joined or out of order across the two pages gives other bytes than single words
    for (u8 size : {16, 32})
        for (int form = 0; form < 16; ++form) {
            const bool load = form & 1, direct = form & 2, onHost = form & 4, pressure = form & 8;
            const int count = size / 4;
            const u32 change = direct ? 0 : 0x11;
            Code code;
            const int p = code.gpr(0);
            int at = p;
            if (onHost) {
                at = code.reg(8);
                code.op(O_RANGE, at, p).lab = 64;
            }
            std::vector<int> values;
            for (int i = 0; i < count; ++i)
                values.push_back(load ? code.reg() : code.gpr(8 + i));
            Pressure held = pressed(code, pressure);
            auto changed = [&](int v) {
                if (direct)
                    return v;
                const int x = code.reg();
                code.imm(O_ALU, x, v, change).sub = A_XOR;
                return x;
            };
            if (!load)
                for (int &v : values)
                    v = changed(v);
            Op &o = code.list(load ? O_LDW : O_STW, -1, "", values);
            o.a = at;
            o.imm = 12;
            o.sz = size;
            o.fl = onHost ? F_HOST : 0;
            for (int i = 0; load && i < count; ++i)
                code.gpr(8 + i, changed(values[size_t(i)]));
            held.release();
            code.finish();
            check(countWords(code, 0) == 1 && countWords(code, F_CTX) == direct, "copy of saved registers");
            const Obj object = emit({code});

            for (int delta = -size - 1; delta <= 1; ++delta) {
                Context context;
                context.gpr[0] = second + u32(delta) - 12;
                for (int i = 0; i < 24; ++i) {
                    context.gpr[8 + i] = 0x01234567u * u32(i + 3);
                    context.fpr[8 + i] = i + 0.5;
                }
                Context wanted = context;
                const Trap guest = trapped([&] {
                    for (int i = 0; i < count; ++i) {
                        auto *const word = reinterpret_cast<volatile u32 *>(host(second + u32(delta + i * 4)));
                        u32 &saved = wanted.gpr[8 + i];
                        if (load)
                            saved = __builtin_bswap32(*word) ^ change;
                        else
                            *word = __builtin_bswap32(saved ^ change);
                    }
                });
                const Trap emitted = trapped([&] { execute(object, context); });
                const std::string where = std::string(load ? "restore " : "save ") + std::to_string(size) + " form " +
                                          std::to_string(form) + " at " + std::to_string(delta);
                // inside one page only v2 splits 32 bytes. it writes the upper half first and reads the lower one first
                const int begin = !load && size == 32 && !g_v3 ? 16 : 0;
                check(emitted.count == guest.count && (delta < 0 || emitted.at == guest.at + begin), where + ": first access");
                check(emitted.before == guest.before, where + ": bytes at the fault");
                check(emitted.front == guest.front && emitted.after == guest.after, where + ": memory");
                check(!std::memcmp(&context, &wanted, sizeof context), where + ": registers");
            }
        }
}

void setup() {
    mapGuest();
    handleFaults();
    g_v3 = false;
    Obj object;
    Asm code(object);
    rejected("movbe on v2", [&] { code.movbe(RAX, Asm::at(RBX), 4, false); });
    rejected("an avx instruction on v2", [&] { code.v3(0, 0x58, 0, 1, 2); });
}
} // namespace

int main() {
    if (runTests({{"setup", setup}}))
        return 1;
    if (!hostV3())
        std::puts("v3 skipped, this cpu does not have it");
    return runTests({{"random programs", everyTarget<randomPrograms>},
                     {"scalar arithmetic", everyTarget<scalarArithmetic>},
                     {"fused arithmetic", everyTarget<fusedArithmetic>},
                     {"pairs and conversions", everyTarget<pairsAndConversions>},
                     {"slow stores", everyTarget<slowStores>},
                     {"refused ranges", everyTarget<refusedRanges>},
                     {"runs of stores", everyTarget<runs>},
                     {"pairs at the end", everyTarget<pairsAtTheEnd>},
                     {"volatile restores", everyTarget<volatileRestores>},
                     {"saved registers", everyTarget<savedRegisters>},
                     {"call arguments", everyTarget<callArguments>},
                     {"state-free calls", everyTarget<stateFreeCalls>},
                     {"guards", everyTarget<guards>},
                     {"setjmp entry", everyTarget<setjmpEntry>},
                     {"call site slots", everyTarget<siteSlots>},
                     {"frames", everyTarget<frames>}}) != 0;
}
