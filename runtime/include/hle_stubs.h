#pragma once

#include "abi_bridge.h"

#include <cstdio>
#include <cstdlib>
#include <string>

extern thread_local std::string g_layoutPanicControl;
std::string FormatGuestPanic(CpuContext* cpu, const std::string& format);

// VI Utils
void VI_HLE_ForceRetrace(CpuContext* ctx);
void VI_HLE_PollRetrace(CpuContext* ctx);
void VI_HLE_ProcessRetracesDeferred(int maxToProcess);
// deliver due retraces, alarms and audio to a thread that is busy, at most once a millisecond.
void ServiceDeferredTiming();
void VI_HLE_WaitForNextRetracePoll();
// Single owner of the Aurora frame presentation sequence (seal, optional pace
// to the VI retrace boundary, pre-warm the next frame). paceToRetrace is true
// for the GXCopyDisp producer path and false for retrace-context presents.
void VI_HLE_PresentFrame(bool presentedXfb, bool paceToRetrace);
// Late tick start (see late_tick_start.h): hold each tick until shortly before the retrace it waits for.
void VI_HLE_SetLateTickStart(bool enabled);
// GXDrawDone reports the drawing thread; OSSleepThread reports every guest wait.
void VI_HLE_NoteDrawThread();
void VI_HLE_NoteGuestWait();
bool VI_HLE_IsAdvancingRetrace();
bool VI_HLE_ReplacingImplicitBuffer();
uint32_t VI_HLE_TvFormat();
void GX_HLE_PresentDisplayCopy(bool paced = true);
enum class XfbPresent { Wait, Paced, OnCopy };
struct XfbCopy;
XfbPresent VI_HLE_SetXfbReady(const XfbCopy& copy, bool clear);
void Audio_HLE_Tick(CpuContext* ctx, uint32_t deltaMicros);
void Audio_HLE_Poll(CpuContext* ctx);
// Deferred twin of Audio_HLE_Poll for the long host waits that already service
// retraces and alarms (the VI retrace pacing loop, the Aurora frame-worker wait
// callback). Runs the AI DMA tick on an isolated register file the way
// OS_HLE_ProcessAlarmsDeferred does, so it is safe to call from the middle of an
// arbitrary translated function.
void Audio_HLE_PollDeferred();
bool OS_HLE_InterruptsEnabled() noexcept;
extern "C" void OS_HLE_ProcessAlarmsDeferred(int maxToProcess);
void OS_HLE_RescheduleAfterWait();
// lets the other guest threads run for this long, as a synchronous device request does. does nothing where that can't be.
void OS_HLE_BlockThread(uint64_t ticks);
extern "C" void OS_HLE_BeginDeferredGuestCallbacks();
extern "C" void OS_HLE_EndDeferredGuestCallbacks();


// Defines and registers a faithful native reimplementation that REPLACES the translated function
// of that name in the game's MAP.txt:
//   PPC_NATIVE_OVERRIDE(OSDisableInterrupts, OS__DisableInterrupts, int32_t, (), ());
// The translator regex-parses these macros to skip the function at build time (the spellings live
// in Translator.Core/GeneratedMarkers.cs) and reads arg_list as the guest ABI, so the unused
// wrapper keeps it checked against the implementation.
#define PPC_NATIVE_OVERRIDE(symbol, name, ret_type, arg_list, call_list) \
    [[maybe_unused]] static ret_type MKW_DETAIL_MAKE_UNIQUE(native_signature_, __COUNTER__) arg_list { return name call_list; } \
    REGISTER_NATIVE_FUNCTION(symbol, name)

#define PPC_NATIVE_OVERRIDE_VOID(symbol, name, arg_list, call_list) \
    PPC_NATIVE_OVERRIDE(symbol, name, void, arg_list, call_list)
