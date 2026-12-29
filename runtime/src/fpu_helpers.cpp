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

extern "C" double PPC_Fctiw(double value) {
    auto& fpscr = CurrentCpuContext()->fpscr;
    return PpcFctiwInline(value, fpscr, &fpscr);
}

// stfiwx stores the low 32 bits of an FPR as raw integer data with no
// floating-point conversion - the store half of the fctiwz -> stfiwx idiom.
extern "C" void PPC_Stfiwx(uint32_t addr, double fprValue) {
    Memory::Write32(addr, PPC_FprLowWordInline(fprValue));
}
