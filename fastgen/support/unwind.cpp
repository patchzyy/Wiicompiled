// an exception that leaves a guarded call puts the nonvolatile fprs back, like the guard's destructor in
// c++. it only runs while the stack unwinds, an ordinary call never pays for it.
#include "guest_abi/cpu_context.h"
#include <cstddef>
#include <cstring>
#ifdef _WIN32
#include <windows.h>
#else
#include <unwind.h>
#endif

namespace {
// written by Obj::unwind: a count, then the regions. a return address in (begin, end] is inside one.
struct Region {
    uint32_t begin, end; // from the start of the function
    uint32_t mask;
    uint32_t saved; // from the stack pointer of the function's body
};

void restore(const void *data, uint64_t returnOffset, const void *stack, uint64_t pinned) {
    // translated code keeps the context 128 bytes below rbx
    auto *cpu = reinterpret_cast<CpuContext *>(pinned - 128);
    const auto *bytes = static_cast<const char *>(data);
    uint32_t count;
    std::memcpy(&count, bytes, sizeof count);
    bytes += sizeof count;
    for (; count; --count, bytes += sizeof(Region)) {
        Region region;
        std::memcpy(&region, bytes, sizeof region);
        if (returnOffset <= region.begin || returnOffset > region.end)
            continue;
        const auto *saved = static_cast<const char *>(stack) + region.saved;
        for (uint32_t mask = region.mask; mask; mask &= mask - 1, saved += sizeof(PPC_FPR))
            std::memcpy(&cpu->fpr[__builtin_ctz(mask)], saved, sizeof(PPC_FPR));
        return;
    }
}
} // namespace

#ifdef _WIN32
extern "C" EXCEPTION_DISPOSITION fg_unwind_seh(EXCEPTION_RECORD *record, void *stack, CONTEXT *,
                                               DISPATCHER_CONTEXT *frame) {
    constexpr DWORD unwinding = 2 | 4; // also set while a thread exits. the first pass only looks for a handler.
    if (record->ExceptionFlags & unwinding)
        restore(frame->HandlerData, frame->ControlPc - frame->ImageBase - frame->FunctionEntry->BeginAddress, stack,
                frame->ContextRecord->Rbx);
    return ExceptionContinueSearch;
}
#else
extern "C" _Unwind_Reason_Code fg_unwind_dwarf(int version, _Unwind_Action actions, _Unwind_Exception_Class,
                                               _Unwind_Exception *, _Unwind_Context *frame) {
    constexpr int rbx = 3; // dwarf number
    if (version != 1)
        return _URC_FATAL_PHASE1_ERROR;
    if (actions & _UA_CLEANUP_PHASE)
        restore(reinterpret_cast<const void *>(_Unwind_GetLanguageSpecificData(frame)),
                _Unwind_GetIP(frame) - _Unwind_GetRegionStart(frame),
                reinterpret_cast<const void *>(_Unwind_GetCFA(frame)), _Unwind_GetGR(frame, rbx));
    return _URC_CONTINUE_UNWIND;
}
#endif
