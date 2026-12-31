#include "ppc_runtime.h"
#include "isa/ppc_isa_fpscr.h"
#include "memory.h"

#include <cstdint>

// CurrentCpuContext() aborts on a null context (isa/ppc_isa_context.h), so it
// never returns nullptr - none of the helpers below guard against one.
extern "C" void PPC_Mtfsf(uint32_t fieldMask, double source) {
    CpuContext* cpu = CurrentCpuContext();

    if ((fieldMask & 0xFFu) == 0)
        return;
    cpu->fpscr = PpcFpscr::WriteFields(cpu->fpscr, fieldMask, PPC_FprLowWordInline(source));
    MkwApplyHostNiMode(cpu->fpscr);
}

extern "C" void PPC_Mtfsb1(uint32_t bit) {
    CpuContext* cpu = CurrentCpuContext();
    cpu->fpscr = PpcFpscr::WriteBit(cpu->fpscr, bit, true);
    MkwApplyHostNiMode(cpu->fpscr);
}

extern "C" void PPC_Mtfsb0(uint32_t bit) {
    CpuContext* cpu = CurrentCpuContext();
    cpu->fpscr = PpcFpscr::WriteBit(cpu->fpscr, bit, false);
    MkwApplyHostNiMode(cpu->fpscr);
}

extern "C" void PPC_Mtfsfi(uint32_t field, uint32_t value) {
    CpuContext* cpu = CurrentCpuContext();
    cpu->fpscr = PpcFpscr::WriteField(cpu->fpscr, field, value);
    MkwApplyHostNiMode(cpu->fpscr);
}

extern "C" double PPC_Mffs() {
    return PpcPackIntegerWordInline(CurrentCpuContext()->fpscr);
}

extern "C" uint32_t PPC_RecordFpscr(uint32_t cr) {
    return (cr & 0xF0FFFFFFu) | ((CurrentCpuContext()->fpscr >> 4) & 0x0F000000u);
}

extern "C" void PPC_SetResultFlags(uint32_t isSingle, double result) {
    // sorted by bits: the host may treat denormals as zero.
    const uint64_t bits = PpcBitCastToU64Inline(result);
    const uint64_t magnitude = bits & 0x7FFFFFFFFFFFFFFFull;
    const bool negative = bits != magnitude;
    const uint64_t smallestNormal = isSingle ? 0x3810000000000000ull : 0x0010000000000000ull;

    uint32_t flags = 0;
    if (magnitude > 0x7FF0000000000000ull)
        flags = 0x11u;
    else if (magnitude == 0x7FF0000000000000ull)
        flags = negative ? 0x09u : 0x05u;
    else if (magnitude == 0)
        flags = negative ? 0x12u : 0x02u;
    else
        flags = (negative ? 0x08u : 0x04u) | (magnitude < smallestNormal ? 0x10u : 0u);

    uint32_t& fpscr = CurrentCpuContext()->fpscr;
    fpscr = (fpscr & ~0x0001F000u) | (flags << 12);
}

extern "C" void PPC_PsSetResultFlags(uint32_t lane, double result) {
    PPC_SetResultFlags(1, PpcWidenLaneInline(lane ? PpcGetPs1Inline(result) : PpcGetPs0Inline(result)));
}

extern "C" void PPC_SetCompareFlags(uint32_t crField, uint32_t cr) {
    uint32_t& fpscr = CurrentCpuContext()->fpscr;
    fpscr = (fpscr & ~0xF000u) | (((cr >> ((7u - crField) * 4u)) & 0xFu) << 12);
}

extern "C" double PPC_Fctiw(double value) {
    auto& fpscr = CurrentCpuContext()->fpscr;
    return PpcFctiwInline(value, fpscr, &fpscr);
}

// stfiwx stores the low 32 bits of an FPR as raw integer data with no
// floating-point conversion - the store half of the fctiwz -> stfiwx idiom.
extern "C" void PPC_Stfiwx(uint32_t addr, double fprValue) {
    Memory::Write32(addr, PPC_FprLowWordInline(fprValue));
}
