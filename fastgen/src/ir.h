// the operations between the reader and the writers. an op states everything the writer needs
#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>
#include <unordered_map>
#include <algorithm>
typedef std::string_view sv;
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int64_t i64;

// what is not understood stops the build, it is never skipped
struct Bail {
    std::string why;
};

enum Ty : u8 {
    T_VOID,
    T_BOOL,
    T_U8,
    T_I8,
    T_U16,
    T_I16,
    T_U32,
    T_I32,
    T_U64,
    T_I64,
    T_PTR,
    T_F32,
    T_F64,
    T_PAIR,
    T_EXT, // second lane that kept more than a float, held as its double
    T_CTX
};
inline bool isF(Ty t) {
    return t >= T_F32 && t <= T_EXT;
}
inline bool is64(Ty t) {
    return t >= T_U64 && t <= T_PTR;
}
inline bool isSigned(Ty t) {
    return t == T_I8 || t == T_I16 || t == T_I32 || t == T_I64;
}

// condition codes are the x86 ones
enum {
    C_B = 2,
    C_AE = 3,
    C_E = 4,
    C_NE = 5,
    C_BE = 6,
    C_A = 7,
    C_P = 10,
    C_L = 12,
    C_GE = 13,
    C_LE = 14,
    C_G = 15,
    C_FEQ = 16,
    C_FNE = 17
};
enum { A_ADD = 0, A_OR = 1, A_AND = 4, A_SUB = 5, A_XOR = 6 };
enum { S_ROL = 0, S_SHL = 4, S_SHR = 5, S_SAR = 7 };
enum { E_ZX8, E_ZX16, E_SX8, E_SX16, E_MOV32, E_SX32 };

enum OpCode : u8 {
    O_NOP,
    O_LABEL,
    O_JMP,
    O_BR,
    O_BT,
    O_BRF,
    O_SWITCH,
    O_RET,
    O_MOV,
    O_MOVI,
    O_ALU,
    O_IMUL,
    O_SH,
    O_NOT,
    O_NEG,
    O_EXT,
    O_SET,
    O_SETT,
    O_SETF,
    O_SEL,
    O_CLZ,
    O_SHV,
    O_CRI,
    O_CRT,
    O_CRF, // condition register field updates
    O_LDC,
    O_STC,
    O_STCI,
    O_LDCX,
    O_STCX,
    O_LDG,
    O_STG, // with F_HOST through pointer c, or to a and imm when that is null. c = -1: it always is
    O_STGI, // guest memory
    O_LDP,
    O_STP,
    O_STPI,  // resolved host range
    O_LEAG,  // host pointer of a guest address
    O_RANGE, // checked range resolve
    O_LDS,
    O_STS,
    O_LEAS, // local arrays
    O_FMOV,
    O_FZERO,
    O_FBIN,
    O_FNEG,
    O_FABS,
    O_SS2SD,
    O_SD2SS,
    O_MOVD,
    O_MOVR,
    O_WIDEN,
    O_ARS,
    O_ARD,
    O_ADD64,
    O_MUL64,
    O_FORCES,
    O_F25,
    O_CVS,
    O_NARROW,
    O_FMAS,
    O_FMAD,
    O_PBIN,
    O_PFMA,
    O_BC0,
    O_BC1,
    O_SPLAT,
    O_MERGE,
    O_PACK,
    O_PNEG,
    O_PABS,
    O_PACKI,
    O_GETPS0,
    O_LDPAIR,
    O_STPAIR,
    O_STSCP,
    O_RESTF,
    O_SAVEF,
    O_PARAM,
    O_HCALL,
    O_WCALL,
    O_CALLB,
    O_CALLG,
    O_WIT,
    // calls, the contract of x64 and the calls half of the reader
    O_CALLS, // imm = symbol, args/nargs, d = result word 0. a function with plain arguments
    O_RES,   // d = result word sub (1 or 2) of the O_CALLS right before it
    O_BSLOT, // compares the 32 bits of call site slot args with imm, jumps to lab on sub
    O_SYM,   // d = address of host function imm
    // imm = mask, args = place in the local arrays. the calls between the two are one unwind region
    O_GUARD,  // keeps ctx->fpr of every mask bit, lowest first, 8 bytes each
    O_UNGUARD // and puts them back, which an exception does as well
};
struct Op {
    u8 code, sub, sz, fl;
    int d, a, b, c, e;
    i64 imm;
    int lab;
    int args, nargs;
};
// fl bits
enum { F_IMMB = 1, F_CHK = 2, F_PURE = 4, F_NEG = 8, F_SUBT = 16, F_HOST = 32, F_MIN = 64, F_COLDBR = 128 };

struct VReg {
    u8 fp;
    u8 sz;
    bool var; // written more than once, or read later than the next op
};

struct Func {
    sv name;
    std::vector<Op> ops;
    std::vector<VReg> vr;
    std::vector<int> args; // operand lists of calls and wide accesses
    std::vector<std::string> syms;
    std::unordered_map<std::string, int> symIx;
    int nlab = 0, arrBytes = 0, sites = 0;
    int warmEnd = 0;        // ops from here on rarely run
    bool jump = false;      // calls setjmp, its argument is the landing frame
    bool stateFree = false; // plain arguments and results, no CpuContext

    void reset() {
        ops.clear();
        vr.clear();
        args.clear();
        syms.clear();
        symIx.clear();
        nlab = arrBytes = sites = warmEnd = 0;
        jump = stateFree = false;
    }
    int sym(const std::string &s) {
        auto [found, added] = symIx.try_emplace(s, int(syms.size()));
        if (added)
            syms.push_back(s);
        return found->second;
    }
};
