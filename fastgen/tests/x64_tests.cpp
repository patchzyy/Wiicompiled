// runs the emitted code of every target on this machine and compares it with plain c++
#include "driver.h"
#include "programs.h"
#include "reader.h"
#include "x64.h"
#include <array>
#include <cmath>
#include <cstdio>
#include <functional>
#include <map>
#include <random>
#include <set>
#include <utility>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <signal.h>
#include <sys/mman.h>
#include <ucontext.h>
#endif
#include <immintrin.h>

#define SYSV extern "C" __attribute__((sysv_abi))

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

// ---- functions the tests call
SYSV u64 many(u32 a, u32 b, u32 c, u32 d, u32 e, u32 f, u32 g, u64 h, double x, float y) {
    return a + 2 * b + 3 * c + 4 * d + 5 * e + 6 * f + 7 * g + h + u64(x) + u64(y);
}
extern "C" u64 native(u32 a, double x, u32 b, u32 c, u32 d, u32 e) {
    return a + 2 * u64(x) + 3 * b + 4 * c + 5 * d + 6 * e;
}
using Entry = void(__attribute__((sysv_abi)) *)(void *);
using JumpBody = void(__attribute__((sysv_abi)) *)(void *, void *);
extern "C" void entered() { throw std::runtime_error("win64 entry"); }
SYSV void jumprun(void *context, JumpBody body) {
    u32 marker = 0x5150;
    body(context, &marker);
    body(context, &marker);
}
#define WRAPPERS(X)                                                                                                    \
    X(adds) X(subs) X(muls) X(divs) X(addd) X(subd) X(muld) X(divd) X(addr) X(subr) X(mulr) X(divr) X(fmas) X(fmss)    \
    X(fnmas) X(fnmss) X(padd) X(psub) X(pmul) X(pdiv) X(pmadd) X(pmsub) X(widen) X(forces) X(f25) X(narrow) X(cvs)     \
    X(w8) X(w16) X(w32) X(w64) X(m8) X(m16) X(m32) X(m64) X(psql) X(psqst) X(psqscp)
#define DECLARE(name) extern "C" void fgs_##name();
WRAPPERS(DECLARE)

namespace {
const std::map<std::string, const void *> &externals() {
#define ENTRY(name) {"fgs_" #name, reinterpret_cast<const void *>(&fgs_##name)},
    static const std::map<std::string, const void *> table{
        WRAPPERS(ENTRY){"many", reinterpret_cast<const void *>(&many)},
        {"native", reinterpret_cast<const void *>(&native)},
        {"fg_enter", reinterpret_cast<const void *>(&entered)},
        {"fgc_jumprun", reinterpret_cast<const void *>(&jumprun)}};
    return table;
}

u8 *host(u32 address) { return reinterpret_cast<u8 *>(flat + address); }

void mapGuest() {
    constexpr u64 guard = 0x10000, size = (1ull << 32) + 2 * guard;
    auto *base = reinterpret_cast<u8 *>(flat - guard);
    const std::pair<u8 *, size_t> open[] = {{host(ram), 2 * page}, {host(top), page}, {reinterpret_cast<u8 *>(flat - page), page}};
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

// a loaded object: text, constants, data and jumps to functions outside its reach
class Image {
    static constexpr size_t size = 1 << 20;
    static u8 *memory() {
#ifdef _WIN32
        static auto *at = static_cast<u8 *>(VirtualAlloc(nullptr, size, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
#else
        static auto *at = static_cast<u8 *>(
            mmap(nullptr, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
#endif
        return at;
    }
    std::map<std::string, u8 *> symbols;

  public:
    explicit Image(const Obj &o) {
        u8 *const text = memory(), *next = text;
        auto place = [&](const Bytes &bytes) {
            next = text + ((next - text + 15) & ~15);
            check(next + bytes.size() < text + size, "image size");
            std::memcpy(next, bytes.data(), bytes.size());
            return std::exchange(next, next + bytes.size());
        };
        place(o.text);
        u8 *const constants = place(object_constants());
        u8 *const data = place(o.data);
        const auto definitions = o.definitions();
        std::vector<u8 *> address(o.names.size());
        for (size_t i = 0; i < o.names.size(); ++i) {
            if (definitions[i] >= 0) {
                address[i] = symbols[o.names[i]] = text + definitions[i];
                continue;
            }
            auto found = externals().find(o.names[i]);
            check(found != externals().end(), "unknown symbol " + o.names[i]);
            Bytes jump{0xff, 0x25, 0, 0, 0, 0};
            append_value(jump, u64(found->second));
            address[i] = place(jump);
        }
        for (const Reloc &r : o.rt) {
            check(r.type == REL32, "text relocation");
            u8 *const to = r.sym == SYM_CONST ? constants : r.sym == SYM_DATA ? data : address.at(r.sym);
            const auto distance = object_value<int32_t>(o.text, r.off) + int32_t(to - (text + r.off + 4));
            std::memcpy(text + r.off, &distance, 4);
        }
    }
    static u8 *text() { return memory(); }
    void call(const std::string &name, void *context) const {
        reinterpret_cast<Entry>(symbols.at(name))(context);
    }
};

// keeps more values alive than there are registers, so the code between has to use stack slots
struct Pressure {
    Code &code;
    std::vector<int> ints, reals;
    Pressure(Code &c, bool on) : code(c) {
        for (int i = 0; on && i < 16; ++i) {
            ints.push_back(code.gpr(16 + i));
            reals.push_back(code.fpr(16 + i));
        }
    }
    void release() {
        for (int round = 0; round < 3; ++round) // used often, so these win the registers
            for (size_t i = 0; i < ints.size(); ++i) {
                code.gpr(16 + int(i), ints[i]);
                code.fpr(16 + int(i), reals[i]);
            }
    }
};

std::string target() { return std::string(g_windows ? "windows" : "linux") + (g_v3 ? " v3" : " v2"); }

void everyTarget(const std::function<void()> &test) {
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

Obj emit(std::vector<Code> functions, std::vector<int> *frames = nullptr) {
    Obj o;
    for (Code &function : functions) {
        Back back(function, o);
        back.run();
        if (frames)
            frames->push_back(back.frameSize);
    }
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
    Image(o).call(g_windows ? name + "_sysv" : name, &context);
}
void execute(const Code &code, Context &context) { execute(emit({code}), context); }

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
                Pressure values(code, pressure);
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
                Pressure values(single, pressure);
                const int d = single.real(4);
                single.op(O_FMAS, d, a, c, b).fl = u8((subtract ? F_SUBT : 0) | (negate ? F_NEG : 0));
                single.fpr(0, d);
                values.release();
                single.finish();
            }
            {
                const int a = pair.fpr(1), c = pair.fpr(2), b = pair.fpr(3);
                Pressure values(pair, pressure);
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
                Pressure values(code, pressure);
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
            Pressure values(code, pressure);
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
        for (u32 base : {ram, 0xcc008000u, 0xcdffff00u}) {
            Code code;
            const int p = code.gpr(0), v = code.gpr(1), x = code.fpr(1), y = code.loadFpr(2, 4), from = code.gpr(2);
            Pressure values(code, pressure);
            const int copied = code.reg();
            code.load(copied, from, 0, 2); // stays in guest order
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
            execute(code, context);
            const u64 d = raw(-3.0), s = raw(-3.0f);
            const std::vector<Write> all{{base, 0x01020384},       {base + 4, 0x0384}, {base + 6, 0x84},
                                         {base + 8, 0xa1b2c3d4},   {base + 16, d},     {base + 24, raw(1.5f)},
                                         {base + 28, 0x1234},      {base + 32, d},     {base + 40, d}};
            static constexpr int sizes[] = {4, 2, 1, 4, 8, 4, 2, 8, 8};
            check(writes == (base == ram ? std::vector<Write>{} : all), "slow stores");
            for (size_t i = 0; base == ram && i < all.size(); ++i) {
                u64 stored = 0;
                for (int k = 0; k < sizes[i]; ++k)
                    stored = stored << 8 | *host(all[i].address + u32(k));
                check(stored == (i == 8 ? s | s << 32 : all[i].value), "stored value " + std::to_string(i));
            }
        }
}

void mmioNeighbours() {
    // stores around the edges of the registers, one at a time
    for (i64 disp : {-32768ll, -4ll, 0ll, 4ll, 32764ll})
        for (u32 address : {0xcc000000u, 0xcdfffffcu}) {
            Code code;
            const int p = code.gpr(0), v = code.gpr(1);
            code.store(p, disp, v, 4);
            code.store(p, disp, v, 4);
            code.finish();
            Context context;
            context.gpr[0] = address - u32(disp);
            context.gpr[1] = 77;
            execute(code, context);
            check(writes == std::vector<Write>{{address, 77}, {address, 77}}, "register window");
        }
}

void hostRanges() {
    for (bool pressure : {false, true})
        for (u32 base : {ram + 0x100, 0xcc008000u, 0xfffffffcu}) {
            Code code;
            const int p = code.gpr(0), v = code.gpr(1);
            Pressure values(code, pressure);
            const int h = code.reg(8);
            Op &range = code.op(O_RANGE, h, p);
            range.lab = 32;
            range.sz = 8;
            for (int i = 0; i < 24; ++i) {
                Op &o = i < 8 ? code.store(p, i, v, 1, F_HOST) : code.storeImm(p, i, 0x5a, 1, F_HOST);
                o.c = h;
                o.args = i;
            }
            values.release();
            code.finish();
            std::memset(host(ram), 0xee, page);
            Context context;
            context.gpr[0] = base;
            context.gpr[1] = 0x3c;
            execute(code, context);
            check(writes.size() == (base == ram + 0x100 ? 0u : 24u), "range stores");
            for (u32 i = 0; i < writes.size(); ++i)
                check(writes[i] == Write{base + i, i < 8 ? 0x3cu : 0x5au, true}, "range store order");
            for (u32 i = 0; writes.empty() && i < 64; ++i)
                check(*host(base - 20 + i) == (i < 20 || i >= 44 ? 0xee : i < 28 ? 0x3c : 0x5a), "filled bytes");
        }
}

// without a pointer the runtime gets every store, also where there is no memory. a flat one would fault here
void refusedRanges() {
    for (bool pressure : {false, true})
        for (bool never : {false, true}) // known when it is compiled, or only when it runs
            for (u32 base : {0x00001000u, 0xfffffff0u, 0xcc008000u, ram}) {
                Code code;
                const int p = code.gpr(0), v = code.gpr(1), h = code.reg(8);
                const int x = code.fpr(1), y = code.loadFpr(2, 4), from = code.gpr(2), copied = code.reg();
                Pressure values(code, pressure);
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
                    o.c = never ? -1 : h;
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

void fills() {
    // every length and element size inside a page and over two, with a store outside the run on both sides
    for (u8 size : {1, 2, 4})
        for (int count = 1; count <= 40; ++count)
            for (int form = 0; form < 8; ++form) { // register, float register, constant, zero. then the same downwards
                const int kind = form % 4;
                const bool falls = form >= 4;
                if (kind == 1 && size != 4)
                    continue;
                Code code;
                const int p = code.gpr(0), v = kind == 1 ? code.loadFpr(0, 4) : code.gpr(1);
                for (int i = 0; i < count; ++i) {
                    const int at = 64 + (falls ? count - 1 - i : i) * size;
                    if (kind < 2)
                        code.store(p, at, v, size);
                    else
                        code.storeImm(p, at, kind == 2 ? 0x0102f384 : 0, size);
                }
                code.finish();
                Code planned = code; // the writer changes what it gets
                Obj unused;
                Back back(planned, unused);
                back.run();
                const std::string what = std::to_string(size) + "x" + std::to_string(count) + " form " + std::to_string(form);
                const bool wide = count > 8, shared = kind < 2 && size > 1 && count >= 4;
                check(back.fills.size() == (g_windows && !falls && (wide || shared)), "merged stores " + what);
                for (const auto &fill : back.fills)
                    check(fill.way == (wide ? Back::Fill::Vector : Back::Fill::Run) && fill.checked == wide &&
                              fill.members.size() == size_t(count) && fill.bytes == count * size,
                          "way to store " + what);
                const Obj object = emit({code});
                const u32 word = kind == 0 ? 0xc1b2a394 : kind == 1 ? u32(raw(-1.1f)) : kind == 2 ? 0x0102f384 : 0;
                for (u32 start : {ram, second - 64 - 7}) {
                    std::memset(host(start), 0xee, 300);
                    Context context;
                    context.gpr[0] = start;
                    context.gpr[1] = 0xc1b2a394;
                    context.fpr[0] = value<double>(raw(-1.1f));
                    execute(object, context);
                    for (int i = 0; i < 300; ++i) {
                        const int at = i - 64;
                        const u8 want = at < 0 || at >= count * size ? 0xee : u8(word >> 8 * (size - 1 - at % size));
                        check(*host(start + u32(i)) == want, "fill " + what);
                    }
                }
            }
}

void fillOrder() {
    // a load between two equal stores has to see the first one only
    Code code;
    const int p = code.gpr(0), d = code.reg();
    code.storeImm(p, 0, 0, 4);
    code.load(d, p, 4, 4);
    code.storeImm(p, 4, 0, 4);
    code.gpr(1, d);
    code.finish();
    std::memset(host(ram), 0x11, 16);
    Context context;
    context.gpr[0] = ram;
    execute(code, context);
    check(context.gpr[1] == 0x11111111 && *host(ram + 7) == 0, "load between stores");
}

// ---- runs of equal stores that reach a held page
enum RunOrder { Rising, Falling, Outward, RunOrders }; // outward goes to both sides of its first store
enum RunValue { FromRegister, FromSingle, FromConstant, FromZero, RunValues };
constexpr int runSizes[] = {1, 2, 4}, runCounts[] = {2, 4, 5, 7, 8, 9, 16, 17};
constexpr u32 runConstant = 0x0102f384;

// where the store number i of a run goes
constexpr int element(int order, int i, int count) {
    if (order != Outward)
        return order == Rising ? i : count - 1 - i;
    const int middle = (count - 1) / 2;
    return i & 1 ? middle + (i + 1) / 2 : middle - i / 2;
}

struct RunCase {
    int size, count, order, value;
    void (*compiled)(u8 *, u32); // the same plain stores from the compiler of this test
};
template <int n> struct Run {
    static constexpr int value = n % RunValues, order = n / RunValues % RunOrders, rest = n / RunValues / RunOrders;
    static constexpr int count = runCounts[rest % std::size(runCounts)], size = runSizes[rest / std::size(runCounts)];
};
template <int size> __attribute__((always_inline)) inline void plainStore(u8 *to, u32 v) {
    const u32 x = size == 1 ? v : size == 2 ? __builtin_bswap16(u16(v)) : __builtin_bswap32(v);
    std::memcpy(to, &x, size);
}
template <int n> __attribute__((noinline)) void plainRun(u8 *to, u32 word) {
    using R = Run<n>;
    const u32 v = R::value == FromConstant ? runConstant : R::value == FromZero ? 0 : word;
    [&]<int... i>(std::integer_sequence<int, i...>) {
        (plainStore<R::size>(to + element(R::order, i, R::count) * R::size, v), ...);
    }(std::make_integer_sequence<int, R::count>{});
}
template <int... n> std::vector<RunCase> runCases(std::integer_sequence<int, n...>) {
    return {RunCase{Run<n>::size, Run<n>::count, Run<n>::order, Run<n>::value, plainRun<n>}...};
}

enum RunBase { FromGuest, FromRange, FromFixed }; // a pointer, a resolved one or a known address

Code runCode(const RunCase &run, RunBase base, u32 start = 0, bool pressure = false) {
    Code code;
    const bool onHost = base == FromRange;
    const int p = base == FromFixed ? -1 : code.gpr(0);
    int h = -1;
    if (onHost) {
        h = code.reg(8);
        Op &range = code.op(O_RANGE, h, p);
        range.lab = run.count * run.size;
        range.sz = 8;
    }
    const int v = run.value == FromRegister ? code.gpr(1) : run.value == FromSingle ? code.loadFpr(0, 4) : -1;
    Pressure values(code, pressure);
    const u8 flags = onHost ? F_HOST : base == FromGuest ? F_CHK : 0;
    for (int i = 0; i < run.count; ++i) {
        const int at = element(run.order, i, run.count) * run.size;
        const i64 to = (base == FromFixed ? i64(start) : 0) + at;
        Op &o = v >= 0 ? code.store(p, to, v, u8(run.size), flags)
                       : code.storeImm(p, to, run.value == FromZero ? 0 : runConstant, u8(run.size), flags);
        if (onHost) {
            o.c = h;
            o.args = at;
        }
    }
    values.release();
    code.finish();
    return code;
}

struct Trap {
    int count;
    i64 at; // from the start of the held page
    std::array<u8, 32> before; // the end of the page in front of it at that moment
    std::array<u8, 96> after; // what the held page has in the end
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
    Trap trap{faults, faults ? i64(faultAt - u64(host(second))) : -1, {}, {}};
    std::memcpy(trap.before.data(), seen, sizeof seen);
    std::memcpy(trap.after.data(), host(second), trap.after.size());
    return trap;
}

// the handler of a held page sees the first address and what was stored before it. compares that with the stores
// one by one in guest order, and says what the compiler of this test makes of the same c++
void runTraps(bool across) {
    static const auto cases = runCases(
        std::make_integer_sequence<int, int(std::size(runSizes) * std::size(runCounts)) * RunOrders * RunValues>{});
    static constexpr const char *orders[] = {"rising", "falling", "outward"}, *bases[] = {"guest ", "range ", "fixed "};
#ifdef __OPTIMIZE__
    const std::string compiler = "compiled c++ ";
#else
    const std::string compiler = "unoptimized c++ ";
#endif
    struct Tally {
        int total = 0, emitted = 0, compiled = 0;
        std::string example;
    };
    std::map<std::string, Tally> tallies;
    for (RunBase base : {FromGuest, FromRange, FromFixed})
        for (const RunCase &run : cases) {
            if (run.value == FromSingle && run.size != 4)
                continue;
            Obj object;
            if (base != FromFixed)
                object = emit({runCode(run, base)});
            const u32 word = run.value == FromRegister ? 0xc1b2a394 : run.value == FromSingle ? u32(raw(-1.1f))
                             : run.value == FromConstant ? runConstant : 0;
            // where the run starts in front of the page. with an odd number of halves one store is on both pages
            const int step = std::max(run.size / 2, 1);
            for (int front = across ? step : 0; front < (across ? run.count * run.size : 1); front += step) {
                const u32 start = across ? second - u32(front) : second + 24;
                if (base == FromFixed)
                    object = emit({runCode(run, base, start)});
                const std::string where = std::to_string(run.count) + " x " + std::to_string(run.size) + " bytes from " +
                                          std::to_string(i64(start) - second);
                const Trap guest = trapped([&] {
                    for (int i = 0; i < run.count; ++i) {
                        u8 *const to = host(start + u32(element(run.order, i, run.count) * run.size));
                        if (run.size == 1)
                            *static_cast<volatile u8 *>(to) = u8(word);
                        else if (run.size == 2)
                            *reinterpret_cast<volatile u16 *>(to) = __builtin_bswap16(u16(word));
                        else
                            *reinterpret_cast<volatile u32 *>(to) = __builtin_bswap32(word);
                    }
                });
                const Trap compiled = trapped([&] { run.compiled(host(start), word); });
                Context context;
                context.gpr[0] = start;
                context.gpr[1] = word;
                context.fpr[0] = value<double>(raw(-1.1f));
                const Trap emitted = trapped([&] { execute(object, context); });
                check(guest.count == 1 && emitted.count == 1, where + ": faults");
                check(writes.empty() && emitted.after == guest.after, where + ": stored bytes");

                const std::string form = std::string(bases[base]) + orders[run.order];
                auto compare = [&](const std::string &what, auto read, auto show) {
                    Tally &tally = tallies[form + " " + what];
                    ++tally.total;
                    tally.compiled += read(compiled) != read(guest);
                    if (read(emitted) != read(guest) && !tally.emitted++)
                        tally.example = where + ": guest " + show(guest) + ", fastgen " + show(emitted) + ", " + compiler +
                                        show(compiled);
                };
                compare("first trap", [](const Trap &t) { return t.at; }, [](const Trap &t) { return std::to_string(t.at); });
                if (across)
                    compare("bytes before it", [](const Trap &t) { return t.before; }, [&](const Trap &t) {
                        int stored = 0; // of the last bytes in front of the page
                        for (u32 i = 0; i < t.before.size(); ++i)
                            stored += t.before[i] != u8((32 + i) * 5 + 3);
                        return std::to_string(stored);
                    });
            }
        }
    std::string failures;
    for (const auto &[what, tally] : tallies)
        if (tally.emitted)
            failures += "\n    " + what + ": fastgen differs in " + std::to_string(tally.emitted) + " of " +
                        std::to_string(tally.total) + ", " + compiler + "in " + std::to_string(tally.compiled) + ". " +
                        tally.example;
    check(failures.empty(), failures);
}
void runTrapsInside() { runTraps(false); }
void runTrapsAcross() { runTraps(true); }

// equal bytes may come from stores of several widths, each of them stays whole on its way to a held page
void mixedRuns() {
    constexpr int sizes[] = {4, 4, 2, 1, 1, 4, 2, 2, 1, 1, 4};
    for (bool onHost : {false, true})
        for (u32 byte : {0u, 0x55u}) {
            Code code;
            const int p = code.gpr(0);
            int h = -1, bytes = 0;
            if (onHost) {
                h = code.reg(8);
                code.op(O_RANGE, h, p).lab = 26;
            }
            for (int size : sizes) {
                Op &o = code.storeImm(p, bytes, byte * 0x01010101u, u8(size), onHost ? F_HOST : F_CHK);
                if (onHost) {
                    o.c = h;
                    o.args = bytes;
                }
                bytes += size;
            }
            code.finish();
            const Obj object = emit({code});
            for (int front = 0; front < bytes; ++front) {
                const Trap guest = trapped([&] {
                    u8 *to = host(second - u32(front));
                    for (int size : sizes) {
                        if (size == 1)
                            *static_cast<volatile u8 *>(to) = u8(byte);
                        else if (size == 2)
                            *reinterpret_cast<volatile u16 *>(to) = u16(byte * 0x0101u);
                        else
                            *reinterpret_cast<volatile u32 *>(to) = byte * 0x01010101u;
                        to += size;
                    }
                });
                Context context;
                context.gpr[0] = second - u32(front);
                const Trap emitted = trapped([&] { execute(object, context); });
                check(guest.count == 1 && emitted.count == 1 && emitted.at == guest.at && emitted.before == guest.before &&
                          emitted.after == guest.after,
                      std::string(onHost ? "range" : "guest") + " stores of several widths from -" + std::to_string(front));
            }
        }
}

void witnesses() {
    // the unchecked store relies on the load before it, even when nothing uses the value
    auto size = [](bool load, bool witness) {
        Code code;
        const int p = code.gpr(0), v = code.gpr(1), unused = code.reg();
        if (load)
            code.load(unused, p, 0, 4);
        if (witness)
            code.op(O_WIT, -1, unused);
        code.store(p, 0, v, 4, 0);
        code.finish();
        return emit({code}).text.size();
    };
    check(size(true, true) > size(false, false), "witnessed load is gone");
    check(size(true, false) == size(false, false), "unused load is still there");
}

void copies() {
    for (u8 size : {2, 4, 8})
        for (bool fp : {false, true}) {
            if (fp && size == 2)
                continue;
            Code code;
            const int from = code.gpr(0), to = code.gpr(1);
            const int v = code.value(fp, std::max<u8>(size, 4));
            code.load(v, from, 8, size);
            code.store(to, 16, v, size);
            code.finish();
            Context context;
            context.gpr[0] = ram;
            for (u32 target : {ram + 256, 0xcc008000u}) {
                for (u32 i = 0; i < 512; ++i)
                    *host(ram + i) = u8(i * 7 + 129);
                context.gpr[1] = target;
                execute(code, context);
                u64 want = 0;
                for (u32 i = 0; i < size; ++i)
                    want = want << 8 | *host(ram + 8 + i);
                if (target == ram + 256)
                    check(!std::memcmp(host(ram + 8), host(target + 16), size), "copy");
                else
                    check(writes == std::vector<Write>{{target + 16, want}}, "slow copy");
            }
        }
}

void addressWrap() {
    // windows goes to the alias below the guest space, linux wraps first
    u8 *const alias = reinterpret_cast<u8 *>(flat - 16);
    const u32 below = 0x01020304, wrapped = 0x0a0b0c0d;
    for (int i = 0; i < 4; ++i) {
        alias[i] = u8(below >> (24 - 8 * i));
        host(0xfffffff0u)[i] = u8(wrapped >> (24 - 8 * i));
    }
    Code code;
    const int p = code.gpr(0), d = code.reg();
    code.load(d, p, -32, 4);
    code.gpr(1, d);
    code.finish();
    Context context;
    context.gpr[0] = 16;
    execute(code, context);
    check(context.gpr[1] == (g_windows ? below : wrapped), "address wrap");

    Code pair;
    const int q = pair.gpr(0), loaded = pair.real();
    pair.op(O_LDPAIR, loaded, q).imm = 4;
    pair.fpr(0, loaded);
    pair.finish();
    context.gpr[0] = 0xfffffff8u; // crosses the end of the guest space
    execute(pair, context);
    check(helperCalls == 1 && raw(context.fpr[0]) == 0xfffffffcu, "pair at the end");
    context.gpr[0] = 0xcbfffff5u; // its last byte is the first register
    execute(pair, context);
    check(helperCalls == 1 && raw(context.fpr[0]) == 0xcbfffff9u, "pair next to the registers");
}

// only a pair that fits below the end of the guest space is accessed directly, whatever lies behind it
void pairsAtTheEnd() {
    constexpr u32 last = 0xfffffff8u;
    constexpr u64 bits = 0x3fc0000040200000u, swapped = __builtin_bswap64(bits); // 1.5 and 2.5
    Code load, store;
    const int from = load.gpr(0), loaded = load.real();
    Op &read = load.op(O_LDPAIR, loaded, from);
    read.imm = 4;
    read.fl = F_CHK;
    load.fpr(0, loaded);
    load.finish();
    const int to = store.gpr(0), stored = store.fpr(1);
    Op &write = store.op(O_STPAIR, -1, to, stored);
    write.imm = 4;
    write.fl = F_CHK;
    store.finish();
    const Obj loads = emit({load}), stores = emit({store});
    for (u32 address = last - 1; address; ++address) {
        const bool fits = address <= last;
        const std::string where = " at the end + " + std::to_string(i64(address) - last);
        Context context;
        context.gpr[0] = address - 4;
        context.fpr[1] = value<double>(bits);
        if (fits)
            std::memcpy(host(address), &swapped, sizeof swapped);
        execute(loads, context);
        check(helperCalls == !fits && raw(context.fpr[0]) == (fits ? bits : address), "pair load" + where);
        if (fits)
            std::memset(host(address), 0, sizeof swapped);
        execute(stores, context);
        if (fits)
            check(writes.empty() && !std::memcmp(host(address), &swapped, sizeof swapped), "pair store" + where);
        else
            check(writes == std::vector<Write>{{address, bits}}, "pair store" + where);
    }
}

// saved floats only go out in one piece when all a displacement can reach from their base is ordinary memory
void pairWindows() {
    auto refused = [](u32 base) {
        const u64 first = base - 32768u, last = first + 65535;
        return last > 0xffffffffu || (last >= 0xcc000000u && first < 0xce000000u);
    };
    const u32 edges[] = {ram, 0xffffffd4u, 0x8000, 0xffff8000u, 0xcc000000u - 32767, 0xce000000u + 32768};
    for (u32 edge : edges)
        for (u32 base : {edge - 1, edge, edge + 1})
            for (int form = 0; form < 3; ++form) { // register, spilled register, constant
                Code code;
                const i64 away = form < 2 ? -24 : 0;
                const int p = form < 2 ? code.gpr(0) : -1, slow = code.nlab++, end = code.nlab++;
                Pressure values(code, form == 1);
                Op &check_ = code.op(O_BR, -1, p);
                check_.sub = 99;
                check_.imm = form < 2 ? away : i64(base);
                check_.lab = slow;
                check_.fl = F_COLDBR;
                code.gpr(1, code.constant(1));
                code.op(O_JMP).lab = end;
                code.op(O_LABEL).lab = slow;
                code.gpr(1, code.constant(2));
                code.op(O_LABEL).lab = end;
                values.release();
                code.finish();
                Context context;
                context.gpr[0] = base - u32(away);
                execute(code, context);
                check(context.gpr[1] == (refused(base) ? 2u : 1u),
                      "window around " + std::to_string(base) + " form " + std::to_string(form));
            }
    check(refused(0xffffffd4u) && refused(0x7fff) && !refused(0x8000) && !refused(0xffff8000u) && refused(0xffff8001u),
          "edges of the window");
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

void wordPairs() {
    for (bool onHost : {false, true}) {
        Code code;
        const int p = code.gpr(0), high = code.reg(), low = code.reg();
        int at = p;
        if (onHost) {
            at = code.reg(8);
            code.op(O_RANGE, at, p).lab = 64;
        }
        auto access = [&](u8 op, i64 disp) {
            Op &o = code.list(op, -1, "", {high, low});
            o.a = at;
            o.imm = disp;
            o.sz = 8;
            o.fl = onHost ? F_HOST : 0;
        };
        access(O_LDW, 4);
        code.gpr(4, high);
        code.gpr(5, low);
        access(O_STW, 40);
        code.finish();
        for (u32 i = 0; i < 64; ++i)
            *host(ram + i) = u8(i * 5 + 3);
        Context context;
        context.gpr[0] = ram;
        execute(code, context);
        check(!std::memcmp(host(ram + 4), host(ram + 40), 8), "stored words");
        check(context.gpr[4] == 0x171c2126 && context.gpr[5] == 0x2b30353a, "loaded words");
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
    // so a block that is repeated, joined or out of order across the two pages gives other bytes
    constexpr int window = 64;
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
            Pressure held(code, pressure);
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
                const bool touches = delta > -size;
                const int first = touches && delta < 0 ? -delta / 4 : touches ? 0 : count; // words before the fault
                u8 want[2 * window], before[32];
                for (int i = 0; i < 2 * window; ++i)
                    want[i] = u8(i * 5 + 3);
                std::memcpy(host(second - window), want, sizeof want);
                Context context;
                context.gpr[0] = second + u32(delta) - 12;
                for (int i = 0; i < 24; ++i) {
                    context.gpr[8 + i] = 0x01234567u * u32(i + 3);
                    context.fpr[8 + i] = i + 0.5;
                }
                const Context start = context;
                u32 loaded[8];
                for (int i = 0; i <= count; ++i) {
                    if (i == first && touches) {
                        std::memcpy(before, want + window - 32, 32);
                        std::memset(want + window - 32, 0x99, 32);
                    }
                    if (i == count)
                        break;
                    u8 *const word = want + window + delta + i * 4;
                    u32 bits = __builtin_bswap32(start.gpr[8 + i] ^ change);
                    if (load)
                        std::memcpy(&bits, word, 4);
                    else
                        std::memcpy(word, &bits, 4);
                    loaded[i] = __builtin_bswap32(bits) ^ change;
                }
                faults = 0;
                holdSecond(true);
                execute(object, context);
                holdSecond(false);
                const std::string where = std::string(load ? "restore " : "save ") + std::to_string(size) + " form " +
                                          std::to_string(form) + " at " + std::to_string(delta);
                check(faults == int(touches), where + ": faults");
                // inside one page only v2 splits 32 bytes. it writes the upper half first and reads the lower one first
                const int begin = !load && size == 32 && !g_v3 ? 16 : 0;
                check(delta < 0 || faultAt == u64(host(second + u32(delta + begin))), where + ": first access");
                check(!touches || !std::memcmp(seen, before, sizeof before), where + ": bytes at the fault");
                check(!std::memcmp(host(second - window), want, sizeof want), where + ": memory");
                for (int i = 0; i < 24; ++i) {
                    check(context.gpr[8 + i] == (load && i < count ? loaded[i] : start.gpr[8 + i]), where + ": registers");
                    check(raw(context.fpr[8 + i]) == raw(start.fpr[8 + i]), where + ": float registers");
                }
            }
        }
}

void savedRegisterOrder() {
    enum { Plain, Copies, Others, Reads, Writes, Helper, UsedTwice, Gap, Label, TwoWays, Cases };
    for (bool load : {false, true})
        for (int kind = 0; kind < Cases; ++kind) {
            Code code;
            const int p = code.gpr(0);
            std::vector<int> values;
            auto place = [&](int i) { return 8 + i + (kind == Gap && i == 3); };
            for (int i = 0; i < 4; ++i)
                values.push_back(load ? code.reg() : code.gpr(place(i)));
            auto block = [&] {
                Op &o = code.list(load ? O_LDW : O_STW, -1, "", values);
                o.a = p;
                o.sz = 16;
            };
            if (load)
                block();
            if (kind == Copies)
                for (int &v : values) {
                    const int copy = code.reg();
                    code.op(O_MOV, copy, v);
                    v = copy;
                }
            else if (kind == Others)
                code.gpr(12, p);
            else if (kind == Reads)
                code.gpr(3, code.gpr(9));
            else if (kind == Writes)
                code.gpr(9, p);
            else if (kind == Helper)
                code.store(p, 64, p, 4);
            else if (kind == Label || kind == TwoWays) {
                const int next = code.nlab++;
                if (kind == TwoWays) {
                    Op &o = code.imm(O_BR, -1, p, 0);
                    o.sub = C_E;
                    o.lab = next;
                }
                code.op(O_LABEL).lab = next;
            }
            if (!load)
                block();
            else
                for (int i = 0; i < 4; ++i)
                    code.gpr(place(i), values[size_t(i)]);
            if (kind == UsedTwice)
                code.gpr(3, values[1]);
            code.finish();
            const bool direct = kind == Plain || kind == Copies || kind == Others || kind == Label ||
                                (!load && (kind == Reads || kind == UsedTwice));
            const std::string where = (load ? "restore case " : "save case ") + std::to_string(kind);
            check(countWords(code, F_CTX) == direct, where + ": copy");

            for (u32 i = 0; i < 16; ++i)
                *host(ram + i) = u8(i * 5 + 3);
            Context context;
            for (u32 i = 0; i < 32; ++i)
                context.gpr[i] = 0x01020304u * (i + 1);
            context.gpr[0] = ram;
            Context want = context;
            u32 words[4];
            for (int i = 0; i < 4; ++i) {
                std::memcpy(&words[i], host(ram + u32(i) * 4), 4);
                words[i] = load ? __builtin_bswap32(words[i]) : context.gpr[place(i)];
            }
            if (kind == Others)
                want.gpr[12] = ram;
            if (kind == Reads)
                want.gpr[3] = want.gpr[9];
            if (kind == Writes)
                want.gpr[9] = ram;
            for (int i = 0; load && i < 4; ++i)
                want.gpr[place(i)] = words[i];
            if (kind == UsedTwice)
                want.gpr[3] = words[1];
            execute(code, context);
            check(!std::memcmp(context.gpr, want.gpr, sizeof want.gpr), where + ": registers");
            for (int i = 0; i < 4; ++i)
                check(object_value<u32>(Bytes(host(ram + u32(i) * 4), host(ram + u32(i) * 4 + 4)), 0) ==
                          __builtin_bswap32(words[i]),
                      where + ": memory");
        }

    // the c++ reads the block even when nothing needs it
    Code code;
    const int p = code.gpr(0);
    std::vector<int> unused;
    for (int i = 0; i < 8; ++i)
        unused.push_back(code.reg());
    Op &o = code.list(O_LDW, -1, "", unused);
    o.a = p;
    o.sz = 32;
    code.finish();
    check(countWords(code, 0) == 1, "unused restore is gone");
}

// ---- calls
void helperCallsWithManyArguments() {
    for (bool pressure : {false, true}) {
        Code code;
        std::vector<int> values;
        for (int i = 0; i < 7; ++i)
            values.push_back(code.gpr(i));
        Pressure held(code, pressure);
        values.push_back(code.reg(8));
        code.op(O_EXT, values.back(), values[0]).sub = E_SX32;
        values.push_back(code.fpr(1));
        values.push_back(code.loadFpr(2, 4));
        const int d = code.reg(8);
        code.list(O_HCALL, d, "many", values);
        const int low = code.reg();
        code.op(O_EXT, low, d).sub = E_MOV32;
        code.gpr(8, low);
        code.gpr(9, values[3]); // still alive after the call
        held.release();
        code.finish();
        Context context;
        for (u32 i = 0; i < 32; ++i)
            context.gpr[i] = 100 + i;
        context.fpr[1] = 1000;
        context.fpr[2] = value<double>(raw(50.0f));
        execute(code, context);
        check(context.gpr[8] == u32(many(100, 101, 102, 103, 104, 105, 106, 100, 1000, 50)), "helper arguments");
        check(context.gpr[9] == 103 && context.gpr[31] == 131, "values across a call");
    }
#ifdef _WIN32
    const bool native_ = g_windows;
#else
    const bool native_ = !g_windows;
#endif
    if (!native_)
        return;
    Code code;
    std::vector<int> values{code.gpr(0), code.fpr(1), code.gpr(1), code.gpr(2), code.gpr(3), code.gpr(4)};
    const int d = code.reg();
    code.list(O_WCALL, d, "native", values);
    code.gpr(8, d);
    code.finish();
    Context context;
    for (u32 i = 0; i < 8; ++i)
        context.gpr[i] = 10 + i;
    context.fpr[1] = 7;
    execute(code, context);
    check(context.gpr[8] == native(10, 7, 11, 12, 13, 14), "native arguments");
}

void stateFreeCalls() {
    constexpr int count = 11;
    for (bool pressure : {false, true}) {
        Code callee("g");
        callee.stateFree = true;
        std::vector<int> in;
        for (int i = 0; i < count; ++i) {
            in.push_back(callee.reg(i == 9 ? 8 : 4));
            callee.op(O_PARAM, in.back()).imm = i;
        }
        int sum = callee.constant(0);
        for (int i = 0; i < count; ++i) {
            const int part = callee.reg(), product = callee.reg();
            callee.op(O_EXT, part, in[size_t(i)]).sub = E_MOV32;
            callee.imm(O_IMUL, product, part, i + 1);
            callee.op(O_ALU, sum, sum, product).sub = A_ADD;
        }
        callee.op(O_RET, -1, sum, in[10], in[0]);
        callee.warmEnd = int(callee.ops.size());

        Code caller;
        std::vector<int> out;
        for (int i = 0; i < count; ++i)
            out.push_back(caller.gpr(i));
        Pressure held(caller, pressure);
        out[9] = caller.reg(8);
        caller.op(O_EXT, out[9], out[1]).sub = E_MOV32;
        const int r0 = caller.reg(), r1 = caller.reg(), r2 = caller.reg();
        caller.list(O_CALLS, r0, "g", out);
        caller.op(O_RES, r1).sub = 1;
        caller.op(O_RES, r2).sub = 2;
        caller.gpr(12, r0);
        caller.gpr(13, r1);
        caller.gpr(14, r2);
        held.release();
        caller.finish();
        const Obj object = emit({callee, caller});
        for (const auto &name : object.names)
            check(name != "g" && name != "g_sysv", "state-free function with a public entry");
        Context context;
        u32 want = 0;
        for (u32 i = 0; i < 32; ++i)
            context.gpr[i] = 1000 + i * i;
        for (u32 i = 0; i < count; ++i)
            want += (i + 1) * context.gpr[i == 9 ? 1 : i];
        execute(object, context);
        check(context.gpr[12] == want && context.gpr[13] == 1100 && context.gpr[14] == 1000, "state-free results");
    }
}

void tailCallsAndFrames() {
    for (int bytes : {0, 64, 4088, 5000, 40000, 600000}) {
        Code callee("g");
        const int v = callee.gpr(0), x = callee.reg();
        callee.imm(O_ALU, x, v, 5).sub = A_ADD;
        callee.gpr(0, x);
        callee.finish();
        Code caller;
        caller.arrBytes = bytes;
        if (bytes) {
            const int value = caller.gpr(1), back = caller.reg();
            caller.op(O_STS, -1, value).imm = bytes - 4;
            caller.op(O_LDS, back).imm = bytes - 4;
            caller.gpr(2, back);
        }
        caller.op(O_CALLG).imm = caller.sym("g");
        caller.finish();
        std::vector<int> frames;
        const Obj object = emit({callee, caller}, &frames);
        check(frames[0] == 0 && frames[1] >= bytes, "frame size");
        bool jumps = false;
        for (auto [first, last] : object.epilogues)
            jumps |= object.text[last] == 0xe9;
        check(jumps == (bytes > 0), "tail call epilogue");
        check(object.pdata.size() == 4 * 12, "unwind records");
        Context context;
        context.gpr[0] = 7;
        context.gpr[1] = 1234;
        execute(object, context);
        check(context.gpr[0] == 12 && (!bytes || context.gpr[2] == 1234), "large frame");
    }
}

void setjmpEntry() {
    Code code;
    code.jump = true;
    const int frame = code.reg(8);
    code.op(O_PARAM, frame).sub = 1;
    const int d = code.reg(), count = code.gpr(1), more = code.reg();
    Op &o = code.op(O_ALU, more, count);
    o.fl = F_IMMB;
    o.imm = 1;
    o.sub = A_ADD;
    code.gpr(1, more);
    Op &read = code.op(O_LDP, d, frame);
    read.sz = 4;
    code.gpr(0, d);
    code.finish();
    Context context;
    execute(code, context);
    check(context.gpr[0] == __builtin_bswap32(0x5150) && context.gpr[1] == 2, "setjmp entry");
}

void guards() {
    Code callee("g");
    const int changed = callee.fpr(1);
    callee.fpr(14, changed);
    callee.fpr(31, changed);
    callee.finish();
    Code caller;
    const u32 mask = 1u << 14 | 1u << 31;
    caller.arrBytes = 16;
    Op &save = caller.op(O_GUARD);
    save.imm = mask;
    caller.op(O_CALLG).imm = caller.sym("g");
    Op &restore = caller.op(O_UNGUARD);
    restore.imm = mask;
    caller.finish();
    const Obj object = emit({callee, caller});
    check(object.rx.size() == 1, "guard record");
    Context context;
    context.fpr[1] = 1;
    context.fpr[14] = 2;
    context.fpr[31] = 3;
    execute(object, context);
    check(context.fpr[14] == 2 && context.fpr[31] == 3, "guarded registers");
}

void siteSlots() {
    Code code;
    code.sites = 2;
    const int yes = code.nlab++, end = code.nlab++;
    Op &o = code.op(O_BSLOT);
    o.args = 1;
    o.imm = 1;
    o.sub = C_E;
    o.lab = yes;
    code.gpr(0, code.constant(5));
    code.op(O_JMP).lab = end;
    code.op(O_LABEL).lab = yes;
    code.gpr(0, code.constant(6));
    code.op(O_LABEL).lab = end;
    code.finish();
    Context context;
    execute(code, context);
    check(context.gpr[0] == 6, "call site slot");
}

// a shared check may not let a pair over the end either
void sharedPairsAtTheEnd() {
    constexpr u64 bits = 0x3fc0000040200000u, swapped = __builtin_bswap64(bits);
    constexpr i64 places[] = {-16, -8, 0};
    for (u8 operation : {O_LDPAIR, O_STPAIR, O_STSCP})
        for (bool pressure : {false, true}) {
            Code code;
            const int p = code.gpr(0), v = code.fpr(1), word = code.gpr(1);
            Pressure values(code, pressure);
            code.store(p, -24, word, 4); // the device check alone would do for this one
            for (int i = 0; i < 3; ++i) {
                const bool load = operation == O_LDPAIR;
                Op &o = code.op(operation, load ? code.real() : -1, p, load ? -1 : v);
                const int loaded = o.d;
                o.imm = places[i];
                o.fl = F_CHK;
                if (load)
                    code.fpr(4 + i, loaded);
            }
            values.release();
            code.finish();
            const Obj object = emit({code});
            for (u32 base : {ram + 64, 0xffffffe0u, 0xfffffff8u, 0xfffffff9u, 0xfffffffcu, 0xffffffffu}) {
                const bool crosses = base > 0xfffffff8u;
                const std::string where = " of operation " + std::to_string(operation) + " at " + std::to_string(base);
                std::memset(host(base - 24), 0, crosses ? 24 : 32);
                Context context;
                context.gpr[0] = base;
                context.gpr[1] = 0x01020304;
                context.fpr[1] = operation == O_STSCP ? 1.5 : value<double>(bits);
                const u64 stored = operation == O_STSCP ? __builtin_bswap64(0x3fc000003fc00000u) : swapped;
                if (operation == O_LDPAIR)
                    for (i64 at : places)
                        if (at || !crosses)
                            std::memcpy(host(base + u32(at)), &swapped, sizeof swapped);
                execute(object, context);
                check(*host(base - 24) == 1 && *host(base - 21) == 4, "store next to pairs" + where);
                for (int i = 0; i < 3; ++i) {
                    const bool slow = crosses && !places[i];
                    if (operation == O_LDPAIR)
                        check(raw(context.fpr[4 + i]) == (slow ? base : bits), "shared pair" + where);
                    else if (!slow)
                        check(!std::memcmp(host(base + u32(places[i])), &stored, sizeof stored), "shared pair" + where);
                }
                if (operation == O_LDPAIR)
                    check(helperCalls == crosses, "helper for a shared pair" + where);
                else
                    check(writes == (crosses ? std::vector<Write>{{base, raw(context.fpr[1])}} : std::vector<Write>{}),
                          "helper for a shared pair" + where);
            }
        }
}

void rejectsNewInstructionsOnV2() {
    g_v3 = false;
    Obj object;
    Asm code(object);
    for (int kind = 0; kind < 2; ++kind) {
        bool rejected = false;
        try {
            if (kind)
                code.movbe(RAX, Asm::at(RBX), 4, false);
            else
                code.v3(0, 0x58, 0, 1, 2);
        } catch (const Bail &) {
            rejected = true;
        }
        check(rejected, "newer instruction on v2");
    }
}
} // namespace

int main() {
    const std::pair<const char *, void (*)()> tests[] = {
        {"random programs", randomPrograms},
        {"scalar arithmetic", scalarArithmetic},
        {"fused arithmetic", fusedArithmetic},
        {"pairs and conversions", pairsAndConversions},
        {"slow stores", slowStores},
        {"register window", mmioNeighbours},
        {"host ranges", hostRanges},
        {"refused ranges", refusedRanges},
        {"fills", fills},
        {"fill order", fillOrder},
        {"fills on a held page", runTrapsInside},
        {"fills into a held page", runTrapsAcross},
        {"fills of several widths", mixedRuns},
        {"witnesses", witnesses},
        {"copies", copies},
        {"address wrap", addressWrap},
        {"pairs at the end", pairsAtTheEnd},
        {"shared pairs at the end", sharedPairsAtTheEnd},
        {"window of saved floats", pairWindows},
        {"volatile restores", volatileRestores},
        {"word pairs", wordPairs},
        {"saved registers", savedRegisters},
        {"saved register order", savedRegisterOrder},
        {"helper calls", helperCallsWithManyArguments},
        {"state-free calls", stateFreeCalls},
        {"tail calls and frames", tailCallsAndFrames},
        {"setjmp entry", setjmpEntry},
        {"guards", guards},
        {"call site slots", siteSlots},
    };
    int failed = 0;
    try {
        mapGuest();
        handleFaults();
        rejectsNewInstructionsOnV2();
    } catch (const std::exception &error) {
        std::printf("setup: %s\n", error.what());
        return 1;
    }
    for (auto [name, test] : tests) {
        try {
            everyTarget(test);
            std::printf("ok: %s\n", name);
        } catch (const std::exception &error) {
            std::printf("failed: %s: %s\n", name, error.what());
            ++failed;
        }
    }
    if (!hostV3())
        std::puts("v3 skipped, this cpu does not have it");
    return failed != 0;
}
