// entries of the indirect call table that keep the nonvolatile fprs their function writes
#include "support.h"

FG void fgc_guarded_body(CpuContext *cpu, MkwTranslatedBodyEntry body, uint32_t mask) {
    PpcNonvolatileFprGuard guard(cpu, mask);
    body(cpu);
}
