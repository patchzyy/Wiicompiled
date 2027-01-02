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

        std::chrono::microseconds Interval() const {
            return std::chrono::microseconds(Pal50() ? 20000 : 16666);
        }

        // vi counts half-lines including blanking, independent of the framebuffer size
        uint32_t HalfLines() const {
            return scanMode == VI_NON_INTERLACE ? (Pal50() ? 624 : 526)
                : (Pal50() ? 625 : 525) * ((scanMode & VI_PROGRESSIVE) ? 2 : 1);
        }

        uint32_t CurrentHalfLine(std::chrono::microseconds elapsed) const {
            if (elapsed.count() <= 0) return 0;
            const auto period = Interval().count();
            return static_cast<uint32_t>((elapsed.count() % period) * HalfLines() / period);
        }

        uint32_t CurrentLine(std::chrono::microseconds elapsed) const { return CurrentHalfLine(elapsed) / 2; }

        bool NextField(bool secondField) const {
            // double-strike mode doubles the origin before the field swap
            return secondField != (scanMode != VI_NON_INTERLACE && (viYOrigin & 1u));
        }
    };

    Output pending;
    Output flushed;
    Output current;
    bool pendingSelection = false;
    bool latchedSelection = false;
    bool scanModeChanged = false;
    bool waitForFirstField = false;
    ViDisplayBuffer display;
    XfbPieces pieces;

    // the mode the system menu leaves behind. a pal console set to 60 hz still starts games as pal.
    static uint32_t BootMode(uint32_t bootFormat, bool pal60) {
        if (bootFormat == VI_PAL && pal60) bootFormat = VI_EURGB60;
        const bool known = bootFormat <= VI_DEBUG || bootFormat == VI_EURGB60;
        return VI_TVMODE(known ? bootFormat : VI_NTSC, VI_INTERLACE);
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

    bool Copy(XfbCopy copy) {
        uint32_t address = copy.address;
        copy.address = CanonicalizeGxMainRamAddress(address);
        const uint32_t start = pieces.Add(copy, pending.xfbHeight,
            {display.selected, CanonicalizeGxMainRamAddress(pending.frameBuffer),
             CanonicalizeGxMainRamAddress(flushed.frameBuffer), CanonicalizeGxMainRamAddress(current.frameBuffer)});
        // a few lines to some other place only clear the rest of the efb
        if (copy.antialiased && start == copy.address && copy.lines < pending.xfbHeight / 4) return false;
        address -= copy.address - start;
        const bool part = copy.antialiased || start != copy.address;
        const bool present = display.Copy(start) && (!part || pieces.Whole(start));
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
        pieces.Flip();
        return display.Flush(CanonicalizeGxMainRamAddress(flushed.frameBuffer)) && !waitForFirstField;
    }

    bool ReplacingImplicitBuffer() const {
        return !latchedSelection && display.selected && current.frameBuffer && current.frameBuffer != flushed.frameBuffer;
    }

    bool Latch(bool secondField) {
        // a scan change holds all shadow registers until the first field
        if (waitForFirstField && secondField) return false;
        waitForFirstField = false;
        current = flushed;
        if (display.selected) latchedSelection = true;
        pieces.Retrace();
        const uint32_t shown = CanonicalizeGxMainRamAddress(current.frameBuffer);
        return display.Ready(shown) && !pieces.Unfinished(shown);
    }

    // forgets the copies of this frame. returns the framebuffer on show if there were several.
    uint32_t TakeSplit() {
        const bool several = pieces.Count() > 1;
        pieces.Clear();
        if (!several) return 0;
        return display.selected ? display.selected : display.ready;
    }
};
