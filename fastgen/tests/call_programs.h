// calls, guards, call site slots and frames. they do the same on every backend
#pragma once
#include "programs.h"

#ifdef __x86_64__
#define SYSV_ABI __attribute__((sysv_abi))
#else
#define SYSV_ABI
#endif
#define SYSV extern "C" SYSV_ABI

// more of what only the test of a backend knows
void trash();                          // what a c++ function may do to the registers
Pressure pressed(Code &code, bool on); // more values than registers, so what comes after it is on the stack
void run(const std::vector<Code> &functions, Context &context, const std::string &name = "f");

struct Kind {
    bool fp;
    u8 size;
    bool operator==(const Kind &) const = default;
};
inline constexpr Kind word{false, 4}, wide{false, 8}, real4{true, 4}, real8{true, 8};

inline int loadAt(Code &code, Kind kind, int offset) {
    const int v = code.value(kind.fp, kind.size);
    Op &o = code.op(O_LDC, v);
    o.imm = offset;
    o.sz = kind.size;
    return v;
}
inline void storeAt(Code &code, int v, int offset) {
    Op &o = code.op(O_STC, -1, v);
    o.imm = offset;
    o.sz = code.vr[size_t(v)].sz;
}

// ---- functions the programs call
inline u64 recorded[20];
SYSV inline void record(u32 a, double b, u64 c, float d, u32 e, u32 f, double g, u64 h, u32 i, float j, double k, u32 l,
                        u64 m, double n, double o, float p, double q, u32 r, float s, u64 t) {
    const u64 all[] = {a,      raw(b), c, raw(d), e,      f,      raw(g), h, i,      raw(j),
                       raw(k), l,      m, raw(n), raw(o), raw(p), raw(q), r, raw(s), t};
    std::memcpy(recorded, all, sizeof all);
    trash();
}
SYSV inline u64 mix(u32 a, u32 b, u32 c) {
    trash();
    return 0xdead000000000000 | u32(a * 31 + (b ^ c >> 3) + 7); // only the low half is a result
}
SYSV inline void changeFprs(Context *context) {
    trash();
    for (double &x : context->fpr)
        x = -1.5;
}
SYSV inline u32 indirect(u64(SYSV_ABI *function)(u32, u32, u32), u64 *slot, u32 x) {
    trash();
    *slot = x;
    return u32(function(x, 2, 3));
}
SYSV inline u32 landed(const u32 *frame, u32 x) {
    trash();
    return *frame + x;
}
// the runtime goes on with the same frame after every jump that lands in it
SYSV inline void fgc_jumprun(void *context, void(SYSV_ABI *body)(void *, void *)) {
    trash();
    u64 frame = 0x5150;
    body(context, &frame);
    body(context, &frame);
}
// with the calling convention of this machine
extern "C" inline double native(u32 a, double b, u32 c, float d, u32 e, u32 f) {
    return a + 2 * b + 3.0 * c + 4 * d + 5.0 * e + 6.0 * f;
}
#define FUNCTION(name) {#name, reinterpret_cast<const void *>(&name)}
#define CALL_FUNCTIONS                                                                                                 \
    FUNCTION(record), FUNCTION(mix), FUNCTION(changeFprs), FUNCTION(indirect), FUNCTION(landed), FUNCTION(fgc_jumprun), \
        FUNCTION(native)

// ---- what the programs start with and leave behind, in a part of the context nothing else uses
constexpr int slotAt(int n) { return int(offsetof(Context, more)) + n * 8; }
inline u64 slot(const Context &context, int n) {
    u64 x;
    std::memcpy(&x, &context.more[n * 2], 8);
    return x;
}
inline Context randomContext(u32 seed) {
    std::mt19937 random(seed);
    u32 words[sizeof(Context) / 4];
    for (u32 &x : words)
        x = u32(random());
    Context context;
    std::memcpy(&context, words, sizeof context);
    return context;
}
inline bool sameRegisters(const Context &a, const Context &b) { return !std::memcmp(&a, &b, offsetof(Context, more)); }

inline void callArguments() {
    const Kind types[] = {word,  real8, wide, real4, word,  word,  real8, wide, word,  real4,
                          real8, word,  wide, real8, real8, real4, real8, word, real4, wide}; // of record
    constexpr int count = int(std::size(types));
    for (bool pressure : {false, true}) {
        Code code;
        Pressure held = pressed(code, pressure);
        std::vector<int> arguments;
        for (int i = count; i-- > 0;) // backwards, so most of them are in each other's place
            arguments.insert(arguments.begin(), loadAt(code, types[i], slotAt(i)));
        code.list(O_HCALL, -1, "record", arguments);
        for (int i = 0; i < count; ++i) // they are still alive
            storeAt(code, arguments[size_t(i)], slotAt(i));
        held.release();
        code.finish();
        Context context = randomContext(9);
        const Context start = context;
        run({code}, context);
        for (int i = 0; i < count; ++i)
            check(recorded[i] == (types[i].size == 8 ? slot(start, i) : u32(slot(start, i))), "argument " + std::to_string(i));
        check(!std::memcmp(&context, &start, sizeof start), "values after a call");
    }

#ifdef _WIN32
    if (!g_windows)
        return;
#else
    if (g_windows)
        return;
#endif
    Code code;
    const int a = code.gpr(0), b = code.fpr(1), c = code.gpr(1), d = code.loadFpr(2, 4), e = code.gpr(2), f = code.gpr(3);
    const int result = code.real();
    code.list(O_WCALL, result, "native", {a, b, c, d, e, f});
    code.fpr(0, result);
    code.finish();
    Context context;
    for (u32 i = 0; i < 4; ++i)
        context.gpr[i] = 10 + i;
    context.fpr[1] = 7;
    context.fpr[2] = value<double>(raw(0.5f));
    run({code}, context);
    check(context.fpr[0] == native(10, 7, 11, 0.5f, 12, 13), "arguments of a native function");
}

// plain arguments on both sides, more than there are registers for, and three results. g hands on what its tail call returns
inline void stateFreeCalls() {
    constexpr int count = 12;
    for (bool pressure : {false, true})
        for (bool calls : {false, true}) { // in the callee, its parameters live across that
            Code caller, between("g"), callee("h"), last("k");
            between.stateFree = callee.stateFree = last.stateFree = true;
            std::vector<int> parameters, arguments;
            auto type = [](int i) { return i == 3 || i == 10 ? wide : word; };
            for (int i = 0; i < count; ++i) {
                parameters.push_back(callee.value(false, type(i).size));
                callee.op(O_PARAM, parameters.back()).imm = i;
            }
            int sum = callee.constant(0);
            if (calls) {
                sum = callee.reg();
                callee.list(O_HCALL, sum, "mix", {parameters[8], parameters[0], parameters[9]});
            }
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

            std::vector<int> turned, ends;
            for (int i = 0; i < 3; ++i) {
                turned.push_back(between.reg());
                between.op(O_PARAM, turned.back()).imm = i;
                ends.push_back(last.reg());
                last.op(O_PARAM, ends.back()).imm = i;
            }
            between.list(O_CALLS, -1, "k", {turned[2], turned[0], turned[1]});
            between.finish();
            const int difference = last.reg();
            last.op(O_ALU, difference, ends[0], ends[1]).sub = A_SUB;
            last.op(O_RET, -1, difference, ends[2]);
            last.warmEnd = int(last.ops.size());

            Pressure held = pressed(caller, pressure);
            for (int i = count; i-- > 0;)
                arguments.insert(arguments.begin(), loadAt(caller, type(i), slotAt(i)));
            const int a = caller.reg(), b = caller.reg(8), c = caller.reg(), d = caller.reg(), e = caller.reg();
            caller.list(O_CALLS, a, "h", arguments);
            caller.op(O_RES, b).sub = 1;
            caller.op(O_RES, c).sub = 2;
            caller.list(O_CALLS, d, "g", {arguments[0], arguments[1], arguments[2]});
            caller.op(O_RES, e).sub = 1;
            int to = 20;
            for (int result : {a, b, c, d, e})
                storeAt(caller, result, slotAt(to++));
            held.release();
            caller.finish();
            Context context = randomContext(33);
            const Context start = context;
            run({caller, between, callee, last}, context);
            auto in = [&](int i) { return u32(slot(start, i)); };
            u32 wanted = calls ? u32(mix(in(8), in(0), in(9))) : 0;
            for (int i = 0; i < count; ++i)
                wanted += i != 5 && type(i) == word ? in(i) * u32(i + 1) : 0;
            check(u32(slot(context, 20)) == wanted, "first result");
            check(slot(context, 21) == (slot(start, 3) ^ slot(start, 10)), "second result");
            check(u32(slot(context, 22)) == in(11), "third result");
            check(u32(slot(context, 23)) == in(2) - in(0) && u32(slot(context, 24)) == in(1), "results through a tail call");
            check(sameRegisters(context, start), "registers after a state-free call");
        }
}

// two guards, one in the other. a call at the very end still has to come back for them
constexpr u32 outerGuard = 1u << 14 | 1u << 31, innerGuard = 1u << 20;
inline std::vector<Code> guardedCode(bool pressure) {
    Code code, callee("g");
    callee.list(O_HCALL, -1, "changeFprs", {-2});
    callee.finish();
    code.arrBytes = 40;
    Pressure held = pressed(code, pressure);
    const int device = code.constant(0xcc008000);
    auto guard = [&](u8 op, u32 mask, int place) {
        Op &o = code.op(op);
        o.imm = mask;
        o.args = place;
    };
    guard(O_GUARD, outerGuard, 8);
    code.store(device, 0, device, 4); // its slow path is far away from here
    guard(O_GUARD, innerGuard, 32);
    code.list(O_CALLG, -1, "g", {});
    guard(O_UNGUARD, innerGuard, 32);
    storeAt(code, code.fpr(20), slotAt(0));
    held.reals.clear(); // the test looks at those of the context
    held.release();
    code.list(O_CALLG, -1, "g", {});
    guard(O_UNGUARD, outerGuard, 8);
    code.finish();
    return {code, callee};
}
inline void guards() {
    for (bool pressure : {false, true}) {
        Context context = randomContext(4);
        const Context start = context;
        run(guardedCode(pressure), context);
        for (int i = 0; i < 32; ++i)
            check(raw(context.fpr[i]) == raw(outerGuard >> i & 1 ? start.fpr[i] : -1.5), "guarded fpr " + std::to_string(i));
        check(slot(context, 0) == raw(start.fpr[20]), "fpr of the inner guard");
        check(!std::memcmp(context.gpr, start.gpr, sizeof start.gpr), "registers after guards");
    }
}

// the body gets a frame of the runtime that lives longer than its own
inline void setjmpEntry() {
    Code caller("caller"), code;
    code.jump = true;
    const int frame = code.reg(8), seen = code.reg(), next = code.reg();
    code.op(O_PARAM, frame);
    const int count = code.gpr(0);
    code.list(O_HCALL, seen, "landed", {frame, count});
    code.imm(O_ALU, next, count, 1).sub = A_ADD;
    code.gpr(0, next);
    code.gpr(1, seen);
    code.finish();
    caller.list(O_CALLG, -1, "f", {});
    caller.gpr(2, caller.gpr(0));
    caller.finish();
    for (const char *entry : {"f", "caller"}) {
        Context context = randomContext(2);
        const u32 before = context.gpr[0];
        run({code, caller}, context, entry);
        check(context.gpr[0] == before + 2, "setjmp function ran again");
        check(context.gpr[1] == 0x5150 + before + 1, "frame of a setjmp function");
        check(entry[0] == 'f' || context.gpr[2] == before + 2, "return to the caller");
    }
}

inline void siteSlots() {
    for (bool pressure : {false, true})
        for (u32 v : {0xfffffffbu, 5u}) {
            Code other("other"), code;
            other.sites = 1;
            other.finish();
            code.sites = 2;
            Pressure held = pressed(code, pressure);
            const int function = code.reg(8), result = code.reg(), x = code.constant(v);
            auto compare = [&](int with, int to) { // 1 when the second slot has it
                const int end = code.nlab++, equal = code.constant(1);
                Op &o = code.op(O_BSLOT);
                o.args = 1;
                o.imm = with;
                o.sub = C_E;
                o.lab = end;
                code.op(O_MOVI, equal).imm = 0;
                code.op(O_LABEL).lab = end;
                storeAt(code, equal, slotAt(to));
            };
            compare(1, 0);
            Op &address = code.op(O_SYM, function);
            address.imm = code.sym("mix");
            address.sz = 8;
            code.list(O_HCALL, result, "indirect", {function, -11, x}); // writes to the second slot
            storeAt(code, result, slotAt(1));
            compare(-5, 2);
            held.release();
            code.finish();
            Context context;
            run({other, code}, context);
            check(u32(slot(context, 0)) == 1, "first value of a slot");
            check(u32(slot(context, 1)) == u32(mix(v, 2, 3)), "call through a slot");
            check(u32(slot(context, 2)) == (v == 0xfffffffb), "compare of a slot");
        }
}

// both ends of a local array, and a call that leaves the frame behind
inline void frames() {
    for (int bytes : {0, 8, 496, 512, 4088, 4096, 5000, 9 * 4096, 40000, 300000})
        for (bool calls : {false, true})
            for (bool pressure : {false, true}) {
                Code code, callee("g");
                callee.gpr(23, callee.gpr(24));
                callee.finish();
                code.arrBytes = bytes;
                Pressure held = pressed(code, pressure);
                const int x = loadAt(code, wide, slotAt(0)), y = loadAt(code, word, slotAt(1));
                const int ends = !bytes ? 0 : bytes == 8 ? 1 : 2;
                auto local = [&](u8 op, int end, int v) {
                    Op &o = code.op(op, op == O_LDS ? v : -1, op == O_STS ? v : -1);
                    o.imm = end ? bytes - 8 : 0;
                    o.sz = 8;
                };
                for (int end = 0; end < ends; ++end)
                    local(O_STS, end, x);
                if (calls) {
                    const int d = code.reg();
                    code.list(O_HCALL, d, "mix", {y, y, y});
                    storeAt(code, d, slotAt(4));
                }
                for (int end = 0; end < ends; ++end) {
                    const int back = code.reg(8);
                    local(O_LDS, end, back);
                    storeAt(code, back, slotAt(2 + end));
                }
                held.release();
                code.list(O_CALLG, -1, "g", {});
                code.finish();
                Context context = randomContext(8), wanted = context;
                run({code, callee}, context);
                wanted.gpr[23] = wanted.gpr[24];
                const std::string where = "frame of " + std::to_string(bytes);
                for (int end = 0; end < ends; ++end)
                    check(slot(context, 2 + end) == slot(wanted, 0), where + ": local array");
                const u32 in = u32(slot(wanted, 1));
                check(!calls || u32(slot(context, 4)) == u32(mix(in, in, in)), where + ": call");
                check(sameRegisters(context, wanted), where + ": registers");
            }
}
