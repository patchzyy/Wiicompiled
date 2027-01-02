// calls whose target is only known by its address. fastgen passes the address and the cache slot of the
// call site, so one copy serves every game. built like the runtime, not like translated code: the
// addresses of guest symbols come from the game it is linked with.
#include "guest_abi/guest_abi.h"
#ifdef MKW_TRANSLATED_CODE
#error "this file would compare against stand-in addresses"
#endif
#define FG extern "C" __attribute__((sysv_abi))

// every slot is 8 bytes and starts as 1, which is also what IndirectDispatchSite starts with
static_assert(sizeof(IndirectDispatchSite) == 8 && sizeof(std::atomic<uintptr_t>) == 8);

namespace {
enum : uintptr_t { kUnresolved = 1, kMissing = 2 };

const TranslatedFunctionInfo *find(uint32_t target, std::atomic<uintptr_t> *slot) {
    const uintptr_t cached = slot->load(std::memory_order_acquire);
    if (cached > kMissing)
        return reinterpret_cast<const TranslatedFunctionInfo *>(cached);
    if (cached == kMissing)
        return nullptr;
    // only the published winner is final
    const bool published = TranslatedFunctionRegistry::IsLookupPublished();
    const auto *info = TranslatedFunctionRegistry::FindByAddressPtr(target);
    if (published)
        slot->store(info ? reinterpret_cast<uintptr_t>(info) : uintptr_t(kMissing), std::memory_order_release);
    return info;
}
} // namespace

FG void fgc_options(CpuContext *cpu, uint32_t target) {
    ApplyRuntimeCallOptions(target, cpu);
}

// the last step of InvokeDirectCpu
FG void fgc_direct(CpuContext *cpu, uint32_t target, std::atomic<uintptr_t> *slot) {
    ApplyRuntimeCallOptions(target, cpu);
    if (!TryDispatchResolvedCpuTarget(find(target, slot), cpu))
        ReportMissingCpuTarget(target, cpu);
}

// the same for a function the translator already chose
FG void fgc_known(CpuContext *cpu, uint32_t target, void (*entry)(CpuContext *), uint32_t mask) {
    ApplyRuntimeCallOptions(target, cpu);
    if (TryGetCpuContext() == cpu) {
        PpcNonvolatileFprGuard guard(cpu, mask);
        entry(cpu);
        return;
    }
    CpuContextScope scope(cpu);
    RecompMod::ScopedTranslatedExecutionAddress execution(target);
    PpcNonvolatileFprGuard guard(cpu, mask);
    entry(cpu);
}

// whether the base game's own function still answers at target. translated code reads 2 and 3 itself.
FG uint32_t fgc_active(uint32_t target, std::atomic<uint64_t> *slot) {
    static_assert(int(BaseTranslatedCpuVerdict::Other) == 1 && int(BaseTranslatedCpuVerdict::Base) == 2);
    std::atomic<BaseTranslatedCpuVerdict> verdict{BaseTranslatedCpuVerdict::Unresolved};
    const bool active = ResolveBaseTranslatedCpuTarget(target, verdict);
    if (const auto known = verdict.load(std::memory_order_relaxed); known != BaseTranslatedCpuVerdict::Unresolved)
        slot->store(1 + uint64_t(known), std::memory_order_release);
    return active;
}

FG const TranslatedFunctionInfo *fgc_registered(uint32_t address) {
    return TranslatedFunctionRegistry::FindByAddressPtr(address);
}

FG void fgc_indirect_cpu(uint32_t target, CpuContext *cpu) {
    InvokeIndirectCpu(target, cpu);
}
FG void fgc_indirect_cpu_site(uint32_t target, CpuContext *cpu, IndirectDispatchSite *site) {
    InvokeIndirectCpu(target, cpu, site);
}
FG void fgc_indirect_jump(uint32_t target, CpuContext *cpu) {
    InvokeIndirectJump(target, cpu);
}
FG void fgc_indirect_jump_site(uint32_t target, CpuContext *cpu, IndirectDispatchSite *site) {
    InvokeIndirectJump(target, cpu, site);
}

FG void fgc_longjmp(CpuContext *cpu, uint32_t target, std::atomic<uintptr_t> *slot, GuestJumpFrame *frame) {
    const uint32_t buffer = cpu->gpr[3];
    const auto *info = find(target, slot);
    if (!info || !info->rawCpuInvoker)
        ReportMissingCpuTarget(target, cpu);
    info->rawCpuInvoker(cpu);
    ResumeGuestJump(cpu, buffer, frame);
}
