// the console's plugs: memory cards and debuggers on the external interface, gamecube controllers on the
// serial one. a pc has neither, so every device is absent. pads come from PADRead's native instead.

#include "guest_interrupt_context.h"
#include "hle/os/guest_interrupt_scope.h"
#include "os_interrupt.h"
#include "hle_stubs.h"
#include "ppc_runtime.h"

#include <cstdint>

namespace {
constexpr uint32_t kSiNoResponse = 8;
} // namespace

// ---- external interface. sdk code gives up on a device that can't be selected, the settings chip included.

extern "C" void EXIInit_HLE() {}
PPC_NATIVE_OVERRIDE_VOID(EXIInit, EXIInit_HLE, (), ());

extern "C" uint32_t EXIProbe_HLE(uint32_t) { return 0; }
PPC_NATIVE_OVERRIDE(__EXIProbe, EXIProbe_HLE, uint32_t, (uint32_t channel), (channel));

extern "C" uint32_t EXIGetID_HLE(uint32_t, uint32_t, uint32_t) { return 0; }
PPC_NATIVE_OVERRIDE(EXIGetID, EXIGetID_HLE, uint32_t, (uint32_t channel, uint32_t device, uint32_t id), (channel, device, id));

extern "C" uint32_t EXISelect_HLE(uint32_t, uint32_t, uint32_t) { return 0; }
PPC_NATIVE_OVERRIDE(EXISelect, EXISelect_HLE, uint32_t, (uint32_t channel, uint32_t device, uint32_t clock), (channel, device, clock));

extern "C" uint32_t EXIDeselect_HLE(uint32_t) { return 0; }
PPC_NATIVE_OVERRIDE(EXIDeselect, EXIDeselect_HLE, uint32_t, (uint32_t channel), (channel));

extern "C" uint32_t EXITransfer_HLE(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) { return 0; }
PPC_NATIVE_OVERRIDE(EXIImm, EXITransfer_HLE, uint32_t, (uint32_t channel, uint32_t buffer, uint32_t length, uint32_t type, uint32_t callback), (channel, buffer, length, type, callback));
PPC_NATIVE_OVERRIDE(EXIDma, EXITransfer_HLE, uint32_t, (uint32_t channel, uint32_t buffer, uint32_t length, uint32_t type, uint32_t callback), (channel, buffer, length, type, callback));

extern "C" uint32_t EXISync_HLE(uint32_t) { return 0; }
PPC_NATIVE_OVERRIDE(EXISync, EXISync_HLE, uint32_t, (uint32_t channel), (channel));

// ---- the development kit's debugger, which talks over the same interface

extern "C" void DBInitComm_HLE() {}
PPC_NATIVE_OVERRIDE_VOID(DBInitComm, DBInitComm_HLE, (), ());

extern "C" void DBInitInterrupts_HLE() {}
PPC_NATIVE_OVERRIDE_VOID(DBInitInterrupts, DBInitInterrupts_HLE, (), ());

extern "C" uint32_t DBQueryData_HLE() { return 0; }
PPC_NATIVE_OVERRIDE(DBQueryData, DBQueryData_HLE, uint32_t, (), ());

extern "C" uint32_t DBTransfer_HLE(uint32_t, uint32_t) { return 0; }
PPC_NATIVE_OVERRIDE(DBRead, DBTransfer_HLE, uint32_t, (uint32_t buffer, uint32_t length), (buffer, length));
PPC_NATIVE_OVERRIDE(DBWrite, DBTransfer_HLE, uint32_t, (uint32_t buffer, uint32_t length), (buffer, length));

// ---- serial interface

extern "C" void SIInit_HLE() {}
PPC_NATIVE_OVERRIDE_VOID(SIInit, SIInit_HLE, (), ());

extern "C" void SISetSamplingRate_HLE(uint32_t) {}
PPC_NATIVE_OVERRIDE_VOID(SISetSamplingRate, SISetSamplingRate_HLE, (uint32_t msec), (msec));

extern "C" void SIRefreshSamplingRate_HLE() {}
PPC_NATIVE_OVERRIDE_VOID(SIRefreshSamplingRate, SIRefreshSamplingRate_HLE, (), ());

extern "C" uint32_t SIEnablePollingInterrupt_HLE(uint32_t enable) {
    static uint32_t enabled = 0;
    const uint32_t previous = enabled;
    enabled = enable != 0;
    return previous;
}
PPC_NATIVE_OVERRIDE(SIEnablePollingInterrupt, SIEnablePollingInterrupt_HLE, uint32_t, (uint32_t enable), (enable));

extern "C" uint32_t SIPolling_HLE(uint32_t) { return 0; }
PPC_NATIVE_OVERRIDE(SIEnablePolling, SIPolling_HLE, uint32_t, (uint32_t channels), (channels));
PPC_NATIVE_OVERRIDE(SIDisablePolling, SIPolling_HLE, uint32_t, (uint32_t channels), (channels));

extern "C" uint32_t SIGetStatus_HLE(uint32_t) { return kSiNoResponse; }
PPC_NATIVE_OVERRIDE(SIGetStatus, SIGetStatus_HLE, uint32_t, (uint32_t channel), (channel));
PPC_NATIVE_OVERRIDE(SIGetType, SIGetStatus_HLE, uint32_t, (uint32_t channel), (channel));

extern "C" uint32_t SIGetResponse_HLE(uint32_t, uint32_t) { return 0; }
PPC_NATIVE_OVERRIDE(SIGetResponse, SIGetResponse_HLE, uint32_t, (uint32_t channel, uint32_t data), (channel, data));

extern "C" void SISetCommand_HLE(uint32_t, uint32_t) {}
PPC_NATIVE_OVERRIDE_VOID(SISetCommand, SISetCommand_HLE, (uint32_t channel, uint32_t command), (channel, command));
PPC_NATIVE_OVERRIDE_VOID(SISetXY, SISetCommand_HLE, (uint32_t x, uint32_t y), (x, y));

// the sdk calls back with the channel, its status and the interrupted context.
extern "C" void SITransfer_HLE(CpuContext* ctx) {
    const uint32_t channel = ctx->gpr[3];
    const uint32_t callback = ctx->gpr[8];
    ctx->gpr[3] = 1;
    if (!callback) return;
    GuestInterruptScope scope;
    GuestInterruptCallbackContext guest;
    GuestOSInterruptContext context(guest.get());
    guest.get()->gpr[3] = channel;
    guest.get()->gpr[4] = kSiNoResponse;
    guest.get()->gpr[5] = context.interrupted();
    InvokeIndirectCpu(callback, guest.get());
}
PPC_NATIVE_OVERRIDE_VOID(SITransfer, SITransfer_HLE, (CpuContext* ctx), (ctx));

extern "C" void SIGetTypeAsync_HLE(CpuContext* ctx) {
    const uint32_t callback = ctx->gpr[4];
    ctx->gpr[4] = kSiNoResponse;
    if (callback) InvokeIndirectCpu(callback, ctx);
    ctx->gpr[3] = kSiNoResponse;
}
PPC_NATIVE_OVERRIDE_VOID(SIGetTypeAsync, SIGetTypeAsync_HLE, (CpuContext* ctx), (ctx));
