// helpers written by hand, and the checks of every layout fastgen writes itself
#include "support.h"

// fastgen writes these layouts itself: a runtime change that moves a field must stop the sdk build here
#define AT(t, f, o) static_assert(offsetof(t, f) == o, #t "::" #f " moved, update fastgen")
AT(CpuContext, gpr, 0);
AT(CpuContext, cr, 128);
AT(CpuContext, lr, 132);
AT(CpuContext, ctr, 136);
AT(CpuContext, xer, 140);
AT(CpuContext, fpscr, 144);
AT(CpuContext, pc, 148);
AT(CpuContext, fpr, 152);
AT(CpuContext, gqr, 408);
AT(CpuContext, hid0, 440);
AT(RawDispatchRecord, entry, 8);
AT(RawDispatchRecord, nonvolatileFprWriteMask, 16);
AT(RawDispatchRecord, body, 24);
AT(RawDispatchRecord, guardedBody, 32);
static_assert(sizeof(RawDispatchRecord) == 40);
AT(StaticIndirectDispatchPage, entryCount, 4);
static_assert(sizeof(StaticIndirectDispatchPage) == 8);
AT(StaticIndirectDispatchSegment, firstPage, 8);
AT(StaticIndirectDispatchSegment, pageCount, 10);
static_assert(sizeof(StaticIndirectDispatchSegment) == 16);
AT(StaticIndirectDispatchTable, segments, 8);
AT(StaticIndirectDispatchTable, entries, 16);
AT(StaticIndirectDispatchTable, entryCount, 24);
AT(StaticIndirectDispatchTable, summaryOverflowClear, 32);
AT(BulkTranslatedFunctionRecord, name, 8);
AT(BulkTranslatedFunctionRecord, entry, 16);
AT(BulkTranslatedFunctionRecord, kind, 24);
AT(BulkTranslatedFunctionRecord, preservesNonvolatileFprs, 25);
AT(BulkTranslatedFunctionRecord, nonvolatileFprWriteMask, 28);
AT(BulkTranslatedFunctionRecord, priority, 32);
AT(BulkTranslatedFunctionRecord, moduleId, 40);
AT(BulkTranslatedFunctionRecord, mustRemainDynamicallyDispatchable, 48);
AT(BulkTranslatedFunctionRecord, body, 56);
static_assert(sizeof(BulkTranslatedFunctionRecord) == 64);
extern "C" void fg_enter(CpuContext *c, MkwTranslatedBodyEntry b) {
    MkwEnterTranslatedBody(c, b);
}
#define S(x)                                                                                                           \
    PpcLoadedSingle {                                                                                                  \
        x                                                                                                              \
    }
FG float fgc_adds(float a, float b) {
    return PpcFaddsSingleInline(S(a), S(b));
}
FG float fgc_subs(float a, float b) {
    return PpcFsubsSingleInline(S(a), S(b));
}
FG float fgc_muls(float a, float b) {
    return PpcFmulsSingleInline(S(a), S(b));
}
FG float fgc_divs(float a, float b) {
    return PpcFdivsSingleInline(S(a), S(b));
}
FG double fgc_addd(double a, double b) {
    return PpcFaddInline(a, b);
}
FG double fgc_subd(double a, double b) {
    return PpcFsubInline(a, b);
}
FG double fgc_muld(double a, double b) {
    return PpcFmulInline(a, b);
}
FG double fgc_divd(double a, double b) {
    return PpcFdivInline(a, b);
}
FG float fgc_addr(double a, double b) {
    return PpcRoundedFaddInline(a, b);
}
FG float fgc_subr(double a, double b) {
    return PpcRoundedFsubInline(a, b);
}
FG float fgc_mulr(double a, double b) {
    return PpcRoundedFmulInline(a, b);
}
FG float fgc_divr(double a, double b) {
    return PpcRoundedFdivInline(a, b);
}
FG float fgc_fmas(float a, float c, float b) {
    return PpcMaddSingleInline<false, false>(S(a), S(c), S(b));
}
FG float fgc_fmss(float a, float c, float b) {
    return PpcMaddSingleInline<true, false>(S(a), S(c), S(b));
}
FG float fgc_fnmas(float a, float c, float b) {
    return PpcMaddSingleInline<false, true>(S(a), S(c), S(b));
}
FG float fgc_fnmss(float a, float c, float b) {
    return PpcMaddSingleInline<true, true>(S(a), S(c), S(b));
}
FG PpcPairVec fgc_padd(PpcPairVec a, PpcPairVec b) {
    return PpcAddPairInline(a, b);
}
FG PpcPairVec fgc_psub(PpcPairVec a, PpcPairVec b) {
    return PpcSubPairInline(a, b);
}
FG PpcPairVec fgc_pmul(PpcPairVec a, PpcPairVec b) {
    return PpcMulPairInline(a, b);
}
FG PpcPairVec fgc_pdiv(PpcPairVec a, PpcPairVec b) {
    return PpcDivPairInline(a, b);
}
FG PpcPairVec fgc_pmadd(PpcPairVec a, PpcPairVec c, PpcPairVec b) {
    return PpcFmaddPairInline(a, c, b);
}
FG PpcPairVec fgc_pmsub(PpcPairVec a, PpcPairVec c, PpcPairVec b) {
    return PpcFmsubPairInline(a, c, b);
}
FG double fgc_widen(float a) {
    return PpcWidenLaneInline(a);
}
FG float fgc_forces(double a) {
    return PpcForceSingleValueInline(a);
}
FG double fgc_f25(double a) {
    return PpcForce25BitInline(a);
}
FG float fgc_narrow(double a) {
    return PpcNarrowPairedOperandInline(a);
}
FG uint32_t fgc_cvs(double a) {
    return MemoryInline::ConvertPpcDoubleToSingleBits(a);
}
FG void fgc_w8(uint32_t a, uint32_t v) {
    MemoryInline::FlatWrite8(a, uint8_t(v));
}
FG void fgc_w16(uint32_t a, uint32_t v) {
    MemoryInline::FlatWrite16(a, uint16_t(v));
}
FG void fgc_w32(uint32_t a, uint32_t v) {
    MemoryInline::FlatWrite32(a, v);
}
FG void fgc_w64(uint32_t a, uint64_t v) {
    MemoryInline::FlatWriteFloat64(a, PpcBitCastToDoubleInline(v));
}
FG double fgc_psql(uint32_t a) {
    return PpcLoadPairPsqFloatDInline<0>(a);
}
FG void fgc_psqst(uint32_t a, double v) {
    PPC_PsqStKnownInline<0u, 0u, 0u>(nullptr, a, v);
}
FG void fgc_psqscp(uint32_t a, double v) {
    PpcStorePairPsqFloatStackFromScalarDInline<0>(a, v);
}
// generic calls: the target and the call site's cache slot come from the caller
enum : uintptr_t { kUnresolved = 1, kMissing = 2 };
static const TranslatedFunctionInfo *FgResolve(uint32_t t, std::atomic<uintptr_t> *s) {
    const auto *i = TranslatedFunctionRegistry::FindByAddressPtr(t);
    if (TranslatedFunctionRegistry::IsLookupPublished())
        s->store(i ? reinterpret_cast<uintptr_t>(i) : uintptr_t(kMissing), std::memory_order_release);
    return i;
}
static inline const TranslatedFunctionInfo *FgInfo(uint32_t t, std::atomic<uintptr_t> *s) {
    const uintptr_t v = s->load(std::memory_order_acquire);
    return v > kMissing    ? reinterpret_cast<const TranslatedFunctionInfo *>(v)
           : v == kMissing ? nullptr
                           : FgResolve(t, s);
}
FG void fgc_direct(CpuContext *c, uint32_t t, std::atomic<uintptr_t> *s) {
    ApplyRuntimeCallOptions(t, c);
    if (!TryDispatchResolvedCpuTarget(FgInfo(t, s), c))
        ReportMissingCpuTarget(t, c);
}
static void FgLongjmp(CpuContext *c, uint32_t t, std::atomic<uintptr_t> *s, GuestJumpFrame *f) {
    const uint32_t buffer = c->gpr[3];
    const auto *info = FgInfo(t, s);
    if (!info || !info->rawCpuInvoker)
        ReportMissingCpuTarget(t, c);
    info->rawCpuInvoker(c);
    ResumeGuestJump(c, buffer, f);
}
FG void fgc_longjmp(CpuContext *c, uint32_t t, std::atomic<uintptr_t> *s, GuestJumpFrame *f) {
    FgLongjmp(c, t, s, f);
}
// the translated body of a function that calls setjmp, entered again after every jump that lands in it
FG void fgc_jumprun(CpuContext *c, __attribute__((sysv_abi)) void (*body)(CpuContext *, GuestJumpFrame *)) {
    GuestJumpFrame frame;
    for (;;) {
        try {
            body(c, &frame);
            return;
        } catch (const GuestJump &j) {
            frame.Land(j, c);
        }
    }
}
