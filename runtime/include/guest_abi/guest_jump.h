#pragma once

#include "guest_abi/dispatch.h"

#include <utility>

// guest setjmp and longjmp. a translated function that calls setjmp keeps a GuestJumpFrame and can be
// entered again after any of those calls. longjmp returns to the caller when it lands in the caller's
// own frame, and unwinds as a GuestJump otherwise.
// games with their own scheduler use OSSaveContext and OSLoadContext the same way.
class GuestJumpFrame {
public:
    GuestJumpFrame() = default;
    ~GuestJumpFrame() {
        if (marked_) Forget();
    }
    GuestJumpFrame(const GuestJumpFrame&) = delete;
    GuestJumpFrame& operator=(const GuestJumpFrame&) = delete;

    // call right before guest setjmp, with its buffer in r3 and its return address in lr
    void Mark(const CpuContext* cpu);
    // the same for OSSaveContext, with its context in r3
    void MarkContext(const CpuContext* cpu);
    // called on entry, before any guest instruction, with this body's guest address
    bool TakeLanding(const CpuContext* cpu, uint32_t owner) noexcept;
    // call from the handler. passes on a jump that belongs to an outer frame.
    void Land(const struct GuestJump& jump, CpuContext* cpu);

private:
    friend void ResumeGuestJump(CpuContext* cpu, uint32_t buffer, GuestJumpFrame* frame);
    void Forget() noexcept;

    uint32_t owner_ = 0;
    bool marked_ = false;
    bool landed_ = false;
};

// deliberately not a std::exception, so no host error handler takes it
struct GuestJump {
    GuestJumpFrame* frame;
    CpuContext cpu;
};

// continues at the registers longjmp restored. only returns when that is inside frame.
void ResumeGuestJump(CpuContext* cpu, uint32_t buffer, GuestJumpFrame* frame);

// continues at the registers OSLoadContext restored, with the target in srr0. only returns when the
// game did not save a context of its own first, so nothing has to come back to this stack.
void ResumeGuestContext(CpuContext* cpu, uint32_t context);

template <uint32_t Target>
inline void InvokeGuestLongjmp(CpuContext* ctx, GuestJumpFrame* frame) {
    const uint32_t buffer = ctx->gpr[3];
    // longjmp replaces the nonvolatile registers, so the usual call guards would undo it
    const auto* info = ResolveDirectCpuTargetInfoCached<Target>();
    if (!info || !info->rawCpuInvoker) ReportMissingCpuTarget(Target, ctx);
    info->rawCpuInvoker(ctx);
    ResumeGuestJump(ctx, buffer, frame);
}
