#pragma once

#include "gx_guest_write.h"
#include "guest_abi/cpu_context.h"
#include "vi_frame_cadence.h"

#include <dolphin/gx/GXStruct.h>
#include <chrono>

// a retrace can interrupt a translated caller with live registers
template <typename Invoke>
void InvokeViInterrupt(const CpuContext& interrupted, uint32_t argument, Invoke&& invoke) {
    CpuContext callback = interrupted;
    callback.gpr[3] = argument;
    CpuContextScope scope(&callback);
    invoke(&callback);
}

// guest pointers retain their original aliases. gx and vi match buffers by physical address.
struct GxDisplayCopy {
    struct Output {
        uint32_t tvFormat = VI_NTSC;
        uint32_t scanMode = VI_INTERLACE;
        uint32_t frameBuffer = 0;
        bool black = false;
        uint32_t renderWidth = 640;
        uint32_t renderHeight = 480;
        uint32_t viXOrigin = 0;
        uint32_t viYOrigin = 0;
        uint32_t xfbWidth = 640;
        uint32_t xfbHeight = 480;

        bool Pal50() const { return tvFormat == VI_PAL || tvFormat == VI_DEBUG_PAL; }

        uint32_t TvFormat() const {
            if (Pal50()) return VI_PAL;
            return tvFormat == VI_MPAL || tvFormat == VI_EURGB60 ? tvFormat : VI_NTSC;
        }

        uint32_t ScanMode() const {
            if (!(scanMode & VI_PROGRESSIVE)) return scanMode;
            // format 8 sets the non-interlace bit but leaves the progressive clock off
            return tvFormat == 8 ? VI_NON_INTERLACE : VI_PROGRESSIVE;
        }

        uint16_t DisplayControl(uint16_t control) const {
            const uint32_t format = tvFormat <= VI_DEBUG ? tvFormat : VI_NTSC;
            const uint32_t scan = (scanMode != VI_INTERLACE ? 4u : 0u) | (scanMode == 3 ? 8u : 0u);
            return static_cast<uint16_t>((control & ~0x30cu) | (format << 8) | scan);
        }

        uint16_t ClockSelect(uint16_t clock) const {
            return static_cast<uint16_t>((clock & ~1u) | (ScanMode() == VI_PROGRESSIVE));
        }

        std::chrono::microseconds Interval() const {
            return std::chrono::microseconds(Pal50() ? 20000 : 16666);
        }

        uint32_t CurrentLine(std::chrono::microseconds elapsed) const {
            if (elapsed.count() <= 0) return 0;
            // vi counts half-lines including blanking, independent of the framebuffer size
            const auto halfLines = scanMode == VI_NON_INTERLACE ? (Pal50() ? 624 : 526)
                : (Pal50() ? 625 : 525) * ((scanMode & VI_PROGRESSIVE) ? 2 : 1);
            const auto period = Interval().count();
            return static_cast<uint32_t>((elapsed.count() % period) * halfLines / (2 * period));
        }

        bool NextField(bool secondField) const {
            // double-strike mode doubles the origin before the field swap
            return secondField != (scanMode != VI_NON_INTERLACE && (viYOrigin & 1u));
        }
    };

    Output pending;
    Output flushed;
    Output current;
    bool pendingSelection = false;
    bool scanModeChanged = false;
    bool waitForFirstField = false;
    ViDisplayBuffer display;

    static uint32_t BootMode(uint32_t bootFormat, uint16_t control, uint16_t clock) {
        uint32_t format = (control >> 8) & 3u;
        // pal60 boots with a pal region and ntsc display timing.
        if (bootFormat == VI_EURGB60 || (bootFormat == VI_PAL && format == VI_NTSC)) {
            format = VI_EURGB60;
        }
        const uint32_t scan = (clock & 1u) ? VI_PROGRESSIVE : (control >> 2) & 1u;
        return VI_TVMODE(format, scan);
    }

    void InitMode(uint32_t mode) {
        pending.tvFormat = flushed.tvFormat = current.tvFormat = mode >> 2;
        pending.scanMode = flushed.scanMode = current.scanMode = mode & 3u;
        scanModeChanged = waitForFirstField = false;
    }

    void ConfigureMode(uint32_t mode, uint32_t bootFormat) {
        pending.tvFormat = mode >> 2;
        if ((pending.tvFormat == VI_NTSC || pending.tvFormat == VI_MPAL) &&
            (bootFormat == VI_NTSC || bootFormat == VI_MPAL)) {
            pending.tvFormat = bootFormat;
        }
        scanModeChanged |= pending.scanMode != (mode & 3u);
        pending.scanMode = mode & 3u;
    }

    void Select(uint32_t address) {
        pending.frameBuffer = address;
        pendingSelection = true;
    }

    bool Copy(uint32_t address) {
        const bool present = display.Copy(CanonicalizeGxMainRamAddress(address));
        if (pendingSelection) return false;
        if (!display.selected) {
            // keep implicit swaps for games without explicit vi selection
            if (!waitForFirstField && !current.frameBuffer && !flushed.frameBuffer) current.frameBuffer = address;
            flushed.frameBuffer = pending.frameBuffer = address;
        }
        return present && !waitForFirstField;
    }

    bool Flush() {
        waitForFirstField |= scanModeChanged;
        scanModeChanged = false;
        flushed = pending;
        if (!pendingSelection) return false;
        pendingSelection = false;
        return display.Flush(CanonicalizeGxMainRamAddress(flushed.frameBuffer)) && !waitForFirstField;
    }

    bool Latch(bool secondField) {
        // a scan change holds all shadow registers until the first field
        if (waitForFirstField && secondField) return false;
        waitForFirstField = false;
        current = flushed;
        return display.ready && display.ready == CanonicalizeGxMainRamAddress(current.frameBuffer);
    }
};
