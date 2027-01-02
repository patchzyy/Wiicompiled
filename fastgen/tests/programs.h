// small programs made of ops, and plain c++ that runs them. what the tests of every backend share
#pragma once
#include "object.h"
#include "testing.h"
#include <bit>
#include <cstddef>
#include <map>
#include <random>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#undef near
#undef far
#else
#include <sys/mman.h>
#endif
#ifdef __APPLE__
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#endif

inline constexpr u32 ram = 0x80001000;
inline constexpr size_t page = 4096;

template <class T> u64 raw(T v) {
    u64 bits = 0;
    std::memcpy(&bits, &v, sizeof v);
    return bits;
}
template <class T> T value(u64 bits) {
    T v;
    std::memcpy(&v, &bits, sizeof v);
    return v;
}
template <class T> bool same(T a, T b) { return raw(a) == raw(b); }

struct Context {
    u32 gpr[32]{}, rest[6]{};
    double fpr[32]{};
    u32 more[64]{};
};
static_assert(offsetof(Context, fpr) == 152);

struct Code : Func {
    explicit Code(sv title = "f") { name = title; }
    int reg(u8 size = 4) { return value(false, size); }
    int real(u8 size = 8) { return value(true, size); }
    int value(bool fp, u8 size) {
        VReg v{};
        v.fp = fp;
        v.sz = size;
        vr.push_back(v);
        return int(vr.size()) - 1;
    }
    Op &op(u8 code, int d = -1, int a = -1, int b = -1, int c = -1) {
        Op o{};
        o.code = code;
        o.sz = 4;
        o.d = d;
        o.a = a;
        o.b = b;
        o.c = c;
        o.e = o.lab = -1;
        ops.push_back(o);
        return ops.back();
    }
    Op &imm(u8 code, int d, int a, i64 v) {
        Op &o = op(code, d, a);
        o.imm = v;
        o.fl = F_IMMB;
        return o;
    }
    int constant(u32 v) {
        const int d = reg();
        op(O_MOVI, d).imm = v;
        return d;
    }
    int gpr(int n) {
        const int d = reg();
        op(O_LDC, d).imm = n * 4;
        return d;
    }
    void gpr(int n, int v) { op(O_STC, -1, v).imm = n * 4; }
    int fpr(int n) { return loadFpr(n, 8); }
    int loadFpr(int n, u8 size) {
        const int d = real(size);
        Op &o = op(O_LDC, d);
        o.imm = 152 + n * 8;
        o.sz = size;
        return d;
    }
    void fpr(int n, int v) {
        const u8 size = vr[v].sz;
        Op &o = op(O_STC, -1, v);
        o.imm = 152 + n * 8;
        o.sz = size;
    }
    Op &store(int base, i64 disp, int v, u8 size, u8 flags = F_CHK) {
        Op &o = op(O_STG, -1, base, v);
        o.imm = disp;
        o.sz = size;
        o.fl = flags;
        return o;
    }
    Op &storeImm(int base, i64 disp, u32 v, u8 size, u8 flags = F_CHK) {
        Op &o = store(base, disp, -1, size, flags | F_IMMB);
        o.lab = int(v);
        return o;
    }
    Op &load(int d, int base, i64 disp, u8 size) {
        Op &o = op(O_LDG, d, base);
        o.imm = disp;
        o.sz = size;
        return o;
    }
    Op &list(u8 code, int d, const std::string &target, std::vector<int> values) {
        const int at = int(args.size()), target_ = target.empty() ? 0 : sym(target);
        args.insert(args.end(), values.begin(), values.end());
        Op &o = op(code, d);
        o.imm = target_;
        o.args = at;
        o.nargs = int(values.size());
        return o;
    }
    void finish() {
        op(O_RET);
        if (!warmEnd)
            warmEnd = int(ops.size());
    }
};

// keeps more values alive than there are registers, so the code between has to use stack slots
struct Pressure {
    Code &code;
    const int first, rounds; // the first register of both kinds, and how often each value goes back
    std::vector<int> ints, reals;
    Pressure(Code &c, int from, int intCount, int realCount, int times = 1) : code(c), first(from), rounds(times) {
        for (int i = 0; i < intCount; ++i)
            ints.push_back(code.gpr(first + i));
        for (int i = 0; i < realCount; ++i)
            reals.push_back(code.fpr(first + i));
    }
    void release() {
        for (int round = 0; round < rounds; ++round) {
            for (size_t i = 0; i < ints.size(); ++i)
                code.gpr(first + int(i), ints[i]);
            for (size_t i = 0; i < reals.size(); ++i)
                code.fpr(first + int(i), reals[i]);
        }
    }
};

// what only the test of a backend knows
const std::map<std::string, const void *> &externals(); // functions the code may call
Bytes farJump(const void *to);
void relocate(const Reloc &r, u8 *at, u64 to);

// a loaded object: text, constants and jumps to functions outside its reach, with the data behind it in memory that
// stays writable. only the newest one can run
class Image {
    static constexpr size_t textSize = 4 << 20, dataSize = 1 << 16;
    struct Memory {
        u8 *text, *data;
        Memory() {
#ifdef _WIN32
            void *got = VirtualAlloc(nullptr, textSize + dataSize, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
            check(got, "executable memory");
#else
            constexpr int rights = PROT_READ | PROT_WRITE | PROT_EXEC;
#ifdef __APPLE__
            void *got = mmap(nullptr, textSize, rights, MAP_PRIVATE | MAP_ANONYMOUS | MAP_JIT, -1, 0);
#else
            void *got = mmap(nullptr, textSize + dataSize, rights, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
#endif
            check(got != MAP_FAILED, "executable memory");
#endif
            text = static_cast<u8 *>(got);
            data = text + textSize;
#ifdef __APPLE__
            got = mmap(data, dataSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            check(got != MAP_FAILED, "data memory");
            data = static_cast<u8 *>(got);
            const i64 distance = data - text;
            check(distance < i64(1) << 31 && distance > -(i64(1) << 31), "data out of reach");
#endif
        }
    };
    static const Memory &memory() {
        static const Memory both;
        return both;
    }
    static void writable([[maybe_unused]] bool on) {
#ifdef __APPLE__
        pthread_jit_write_protect_np(!on);
#endif
    }
    std::map<std::string, u8 *> symbols;

  public:
    explicit Image(const Obj &o) {
        const auto [text, data] = memory();
        u8 *const begin = text, *next = text;
        writable(true);
        auto place = [&](const Bytes &bytes) {
            next = begin + ((next - begin + 15) & ~15);
            check(next + bytes.size() < begin + textSize, "image size");
            std::copy(bytes.begin(), bytes.end(), next);
            return std::exchange(next, next + bytes.size());
        };
        place(o.text);
        u8 *const constants = place(object_constants());
        check(o.data.size() <= dataSize, "image data");
        std::copy(o.data.begin(), o.data.end(), data);
        const auto definitions = o.definitions();
        std::map<u32, u8 *> address{{SYM_CONST, constants}, {SYM_DATA, data}, {SYM_TEXT, text}};
        for (u32 i = 0; i < o.names.size(); ++i) {
            if (definitions[i] >= 0) {
                address[i] = symbols[o.names[i]] = begin + definitions[i];
                continue;
            }
            auto found = externals().find(o.names[i]);
            check(found != externals().end(), "unknown symbol " + o.names[i]);
            address[i] = place(farJump(found->second));
        }
        for (const Reloc &r : o.rt)
            relocate(r, text + r.off, u64(address.at(r.sym)));
        for (const Reloc &r : o.rd)
            relocate(r, data + r.off, u64(address.at(r.sym)));
        writable(false);
#ifdef __APPLE__
        sys_icache_invalidate(text, size_t(next - text));
#else
        __builtin___clear_cache(reinterpret_cast<char *>(text), reinterpret_cast<char *>(next));
#endif
    }
    const void *entry(const std::string &name) const { return symbols.at(name); }
};

// says what integer ops do. a backend's test adds its memory, and the other ops its programs have
struct Interpreter {
    const Code &code;
    u8 *const context;
    const u64 guestStart;
    std::vector<u64> v;

    Interpreter(const Code &program, void *registers, u64 base)
        : code(program), context(static_cast<u8 *>(registers)), guestStart(base) {}
    virtual ~Interpreter() = default;

    virtual u64 read(const Op &o, u32 address) = 0;
    virtual void write(const Op &o, u32 address, u64 v) = 0;
    virtual void other(const Op &o) { throw std::runtime_error("interpreter op " + std::to_string(o.code)); }
    virtual bool taken(const Op &o) const {
        check(o.code == O_BR || o.code == O_BT, "interpreter branch");
        return holds(o.sub, v[o.a], second(o), o.code == O_BT, o.sz == 8);
    }

    static bool holds(int cc, u64 a, u64 b, bool test, bool wide) {
        const u64 both = a & b;
        const i64 sa = test ? (wide ? i64(both) : int32_t(both)) : wide ? i64(a) : int32_t(a);
        const i64 sb = test ? 0 : wide ? i64(b) : int32_t(b);
        switch (cc) {
        case C_B: return !test && a < b;
        case C_AE: return test || a >= b;
        case C_E: return test ? !both : a == b;
        case C_NE: return test ? both : a != b;
        case C_BE: return test ? !both : a <= b;
        case C_A: return test ? both : a > b;
        case C_L: return sa < sb;
        case C_GE: return sa >= sb;
        case C_LE: return sa <= sb;
        case C_G: return sa > sb;
        }
        throw std::runtime_error("condition");
    }
    // without an operand a test is of the first one with itself
    u64 second(const Op &o) const {
        if (o.fl & F_IMMB || (o.b < 0 && o.imm != -1))
            return o.sz == 8 ? u64(o.imm) : u32(o.imm);
        return v[o.b < 0 ? o.a : o.b];
    }
    void set(int d, u64 x) { v[d] = code.vr[d].sz == 8 ? x : u32(x); }
    u32 address(const Op &o) const { return u32((o.a < 0 ? 0 : v[o.a]) + u64(o.imm)); }

    void run() {
        v.assign(code.vr.size(), 0);
        std::map<int, size_t> labels;
        for (size_t i = 0; i < code.ops.size(); ++i)
            if (code.ops[i].code == O_LABEL)
                labels[code.ops[i].lab] = i;
        for (size_t i = 0; i < code.ops.size(); ++i) {
            const Op &o = code.ops[i];
            if (o.code == O_RET)
                return;
            if (o.code == O_JMP || ((o.code == O_BR || o.code == O_BT || o.code == O_BRF || o.code == O_BSLOT) && taken(o)))
                i = labels.at(o.lab);
            else
                step(o);
        }
    }
    void step(const Op &o) {
        const bool wide = o.sz == 8;
        switch (o.code) {
        case O_LABEL:
        case O_BR:
        case O_BT:
        case O_BRF:
        case O_BSLOT: break;
        case O_SET:
        case O_SETT: set(o.d, holds(o.sub, v[o.a], second(o), o.code == O_SETT, wide)); break;
        case O_SEL: set(o.d, holds(o.sub, v[o.a], second(o), o.fl & F_NEG, wide) ? v[o.c] : v[o.e]); break;
        case O_MOV: set(o.d, v[o.a]); break;
        case O_MOVI: set(o.d, wide ? u64(o.imm) : u32(o.imm)); break;
        case O_ALU: {
            const u64 a = v[o.a], b = second(o);
            set(o.d, o.sub == A_ADD ? a + b : o.sub == A_SUB ? a - b : o.sub == A_AND ? a & b : o.sub == A_OR ? a | b : a ^ b);
            break;
        }
        case O_IMUL: set(o.d, v[o.a] * second(o)); break;
        case O_NOT: set(o.d, ~v[o.a]); break;
        case O_NEG: set(o.d, 0 - v[o.a]); break;
        case O_SH: set(o.d, shifted(o.sub, v[o.a], int(o.imm), wide)); break;
        case O_SHV: {
            const bool six = o.fl & F_CHK; // then the word is shifted as 64 bits
            set(o.d, shifted(o.sub, v[o.a], int(v[o.b] & (six || wide ? 63 : 31)), wide || six));
            break;
        }
        case O_CLZ: set(o.d, std::countl_zero(u32(v[o.a]))); break;
        case O_EXT: {
            const u64 a = v[o.a];
            set(o.d, o.sub == E_ZX8    ? u8(a)
                     : o.sub == E_ZX16 ? u16(a)
                     : o.sub == E_SX8  ? u64(int8_t(a))
                     : o.sub == E_SX16 ? u64(int16_t(a))
                     : o.sub == E_SX32 ? u64(i64(int32_t(a)))
                                       : u32(a));
            break;
        }
        case O_CRI: {
            u32 x = (u32(v[o.a]) & ~(0xfu << o.lab)) | u32(second(o)) << o.lab;
            if (o.c >= 0)
                x |= u32(v[o.c]) >> 31 << o.lab;
            set(o.d, x);
            break;
        }
        case O_CRT: {
            const u32 a = u32(v[o.b]), b = o.fl & F_IMMB ? u32(o.imm) : u32(v[o.c]);
            const bool less = o.sub ? int32_t(a) < int32_t(b) : a < b;
            u32 x = (u32(v[o.a]) & ~(0xfu << o.lab)) | (a == b ? 2u : less ? 8u : 4u) << o.lab;
            if (o.e >= 0)
                x |= u32(v[o.e]) >> 31 << o.lab;
            set(o.d, x);
            break;
        }
        case O_LDC: {
            u64 x = 0;
            std::memcpy(&x, context + o.imm, wide ? 8 : 4);
            set(o.d, x);
            break;
        }
        case O_STC: std::memcpy(context + o.imm, &v[o.a], wide ? 8 : 4); break;
        case O_STCI: {
            const u32 x = u32(o.imm);
            std::memcpy(context + o.lab, &x, 4);
            break;
        }
        case O_RANGE: set(o.d, guestStart + address(o)); break;
        case O_LDG:
        case O_LDP: set(o.d, read(o, address(o))); break;
        case O_STG: {
            const bool pointer = o.fl & F_HOST && o.c >= 0;
            write(o, pointer ? u32(v[o.c] + u64(o.args)) : address(o), o.fl & F_IMMB ? u32(o.lab) : v[o.b]);
            break;
        }
        default: other(o);
        }
    }
    static u64 shifted(int sub, u64 a, int count, bool wide) {
        if (sub == S_ROL)
            return wide ? std::rotl(a, count) : std::rotl(u32(a), count);
        if (sub == S_SAR)
            return wide ? u64(i64(a) >> count) : u64(int32_t(a) >> count);
        return sub == S_SHL ? a << count : a >> count;
    }
};

// random statements, branches and loops. everything stays inside two pages of ram
class Generator {
  protected:
    std::mt19937 random;
    Code code;
    std::vector<int> ints, longs;
    int base = -1, range = -1;

    int pick(int n) { return int(random() % u32(n)); }
    template <class T> T any(std::initializer_list<T> list) { return list.begin()[pick(int(list.size()))]; }
    int value() { return ints[pick(int(ints.size()))]; }
    int wide() { return longs[pick(int(longs.size()))]; }
    u32 number() {
        return any<u32>({0u, 1u, 2u, 0xffu, 0x7fu, 0x80u, 0xffffu, 0x7fffffffu, 0x80000000u, 0xffffffffu, u32(random()),
                         u32(random()) & 0xffffu});
    }
    void operand(Op &o) {
        if (pick(2)) {
            o.fl |= F_IMMB;
            o.imm = int32_t(number());
        } else
            o.b = value();
    }
    u8 condition(bool test) {
        return test ? any<u8>({C_E, C_NE}) : any<u8>({C_B, C_AE, C_E, C_NE, C_BE, C_A, C_L, C_GE, C_LE, C_G});
    }
    // what a backend's test has on top: values of its own at both ends, and what may go in a condition field
    virtual void open() {}
    virtual void close() {}
    virtual int field(int v) { return v; }
    virtual void statement() {
        const int d = value(), a = value();
        switch (pick(21)) {
        case 0: code.op(O_MOV, d, a); break;
        case 1: code.op(O_MOVI, d).imm = number(); break;
        case 2:
        case 3:
        case 4: {
            Op &o = code.op(O_ALU, d, a);
            o.sub = any<u8>({A_ADD, A_SUB, A_AND, A_OR, A_XOR});
            operand(o);
            break;
        }
        case 5: operand(code.op(O_IMUL, d, a)); break;
        case 6: {
            Op &o = code.op(O_SH, d, a);
            o.sub = any<u8>({S_ROL, S_SHL, S_SHR, S_SAR});
            o.imm = 1 + pick(31);
            break;
        }
        case 7: {
            const int count = value();
            Op &o = code.op(O_SHV, d, a, count);
            o.sub = any<u8>({S_ROL, S_SHL, S_SHR});
            o.fl = o.sub != S_ROL && pick(2) ? F_CHK : 0;
            break;
        }
        case 8: code.op(any<u8>({O_NOT, O_NEG, O_CLZ}), d, a); break;
        case 9: code.op(O_EXT, d, a).sub = any<u8>({E_ZX8, E_ZX16, E_SX8, E_SX16, E_MOV32}); break;
        case 10: {
            const bool test = pick(2);
            Op &o = code.op(test ? O_SETT : O_SET, d, a);
            o.sub = condition(test);
            operand(o);
            break;
        }
        case 11: {
            const int x = value(), y = value();
            Op &o = code.op(O_SEL, d, a);
            operand(o);
            o.c = x;
            o.e = y;
            o.fl |= pick(2) ? F_NEG : 0;
            o.sub = condition(o.fl & F_NEG);
            break;
        }
        case 12: {
            const int so = pick(2) ? value() : -1;
            const bool fixed = pick(2);
            const int bits = fixed ? pick(16) : field(value());
            Op &o = code.op(O_CRI, d, a);
            if (fixed) {
                o.fl = F_IMMB;
                o.imm = bits;
            } else
                o.b = bits;
            o.c = so;
            o.lab = pick(8) * 4;
            break;
        }
        case 13: {
            const int x = value(), so = pick(2) ? value() : -1;
            Op &o = code.op(O_CRT, d, a, x);
            if (pick(2)) {
                o.fl = F_IMMB;
                o.imm = int32_t(number());
            } else
                o.c = value();
            o.e = so;
            o.sub = u8(pick(2));
            o.lab = pick(8) * 4;
            break;
        }
        case 14:
        case 15: {
            const u8 size = any<u8>({1, 2, 4});
            code.load(d, base, pick(256) * 4, size);
            if (pick(2))
                store(d, size);
            break;
        }
        case 16:
        case 17: {
            const u8 size = any<u8>({1, 2, 4});
            const int count = 1 + pick(10), kind = pick(3), at = pick(64) * 4;
            const u32 constant = number();
            for (int i = 0; i < count; ++i) { // runs of neighbours, some of them equal
                if (kind == 0)
                    code.storeImm(base, at + i * size, pick(8) ? constant : number(), size, pick(4) ? F_CHK : 0);
                else if (kind == 1)
                    code.store(base, at + i * size, a, size, pick(4) ? F_CHK : 0);
                else {
                    Op &o = code.store(base, at + i * size, pick(8) ? a : value(), size, F_HOST);
                    o.c = range;
                    o.args = at + i * size;
                }
            }
            break;
        }
        case 18: {
            const int l = wide(), m = wide();
            code.op(O_EXT, l, a).sub = E_SX32;
            Op &o = code.op(O_ALU, m, m, l);
            o.sub = any<u8>({A_ADD, A_SUB, A_XOR});
            o.sz = 8;
            break;
        }
        case 19: {
            const int l = wide();
            Op &o = code.op(O_SH, l, wide());
            o.sub = any<u8>({S_SHL, S_SHR, S_SAR});
            o.imm = 1 + pick(63);
            o.sz = 8;
            code.op(O_EXT, d, l).sub = E_MOV32;
            break;
        }
        case 20: { // words that only move between the context and memory, maybe with something in the way
            const int count = any<int>({2, 4, 8}), from = pick(24), other = pick(32), way = pick(4);
            const bool load = pick(2);
            std::vector<int> words;
            for (int i = 0; i < count; ++i)
                words.push_back(load ? code.reg() : code.gpr(from + i));
            if (!load && way == 0)
                code.gpr(other, a);
            if (!load && way == 1)
                code.op(O_MOV, d, words[size_t(pick(count))]);
            Op &o = code.list(load ? O_LDW : O_STW, -1, "", words);
            o.a = base;
            o.imm = pick(256) * 4;
            o.sz = u8(count * 4);
            if (load && way == 0)
                code.gpr(other, a);
            for (int i = 0; load && i < count; ++i)
                code.gpr(from + i, words[size_t(i)]);
            if (load && way == 1)
                code.op(O_MOV, d, words[size_t(pick(count))]);
            break;
        }
        }
    }
    void store(int v, u8 size) { code.store(base, pick(256) * 4, v, size, pick(2) ? F_CHK : 0); }
    void block(int depth) {
        for (int i = 3 + pick(8); i > 0; --i) {
            const int kind = depth ? pick(10) : 9;
            if (kind == 0) { // if, else
                const int other = code.nlab++, end = code.nlab++;
                branch(other);
                block(depth - 1);
                code.op(O_JMP).lab = end;
                code.op(O_LABEL).lab = other;
                block(depth - 1);
                code.op(O_LABEL).lab = end;
            } else if (kind == 1) { // loop
                const int counter = code.constant(u32(1 + pick(4))), head = code.nlab++;
                code.op(O_LABEL).lab = head;
                block(depth - 1);
                code.imm(O_ALU, counter, counter, 1).sub = A_SUB;
                Op &o = code.imm(O_BR, -1, counter, 0);
                o.sub = C_NE;
                o.lab = head;
            } else
                statement();
        }
    }
    void branch(int to) {
        const bool test = pick(2);
        Op &o = code.op(test ? O_BT : O_BR, -1, value());
        o.sub = condition(test);
        operand(o);
        o.lab = to;
    }

  public:
    explicit Generator(u32 seed) : random(seed) {}
    virtual ~Generator() = default;
    Code make(int count) {
        for (int i = 0; i < count; ++i)
            ints.push_back(code.gpr(i));
        for (int i = 0; i < 4; ++i) {
            longs.push_back(code.reg(8));
            code.op(O_EXT, longs.back(), value()).sub = E_SX32;
        }
        base = code.constant(ram);
        range = code.reg(8);
        Op &o = code.op(O_RANGE, range, base);
        o.lab = 4096;
        o.sz = 8;
        open();
        block(3);
        close();
        for (int i = 0; i < count; ++i)
            code.gpr(i, ints[i]);
        code.finish();
        return code;
    }
};
