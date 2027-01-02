// gx_transform.cpp - Viewport, Projection, and Matrix Functions
#include "gx_stream_common.h"
#include "netplay_probe.h"
#include "game_hooks.h"
#include <dolphin/gx/GXCommandList.h>

#include <aurora/gfx.h>
#include <dolphin/gx/GXAurora.h>

namespace {
    static void UpdateProjectionVectorFromMatrix(const float* mtxRowMajor, GXProjectionType projType) {
        g_projectionVector[0] = (projType == GX_PERSPECTIVE) ? 0.0f : 1.0f;
        g_projectionVector[1] = mtxRowMajor[0];
        g_projectionVector[3] = mtxRowMajor[5];
        g_projectionVector[5] = mtxRowMajor[10];
        g_projectionVector[6] = mtxRowMajor[11];
        if (projType == GX_PERSPECTIVE) {
            g_projectionVector[2] = mtxRowMajor[2];
            g_projectionVector[4] = mtxRowMajor[6];
        } else {
            g_projectionVector[2] = mtxRowMajor[3];
            g_projectionVector[4] = mtxRowMajor[7];
        }
    }
}

// ============================================================================
// Viewport
// ============================================================================

// Viewport and scissor go to aurora in guest EFB coordinates, mapped to the active render target
// exactly once inside gx::map_logical_viewport/map_logical_scissor. A prior VI origin/scale
// transform double-transformed menu viewports and broke 640x480 overscan, so it was removed.
extern "C" void GX__SetViewportJitter(float l, float t, float w, float h, float nz, float fz, uint32_t f) {
    g_viewportState[0] = l;
    g_viewportState[1] = f == 0 ? t - 0.5f : t;
    g_viewportState[2] = w;
    g_viewportState[3] = h;
    g_viewportState[4] = nz;
    g_viewportState[5] = fz;
    GxWorker::Run([=] { GXSetViewportJitter(l, t, w, h, nz, fz, f); });
}
PPC_NATIVE_OVERRIDE_VOID(GXSetViewportJitter, GX__SetViewportJitter, (float l, float t, float w, float h, float nz, float fz, uint32_t f), (l, t, w, h, nz, fz, f));

extern "C" void GX__SetViewport(float l, float t, float w, float h, float nz, float fz) {
    GX__SetViewportJitter(l, t, w, h, nz, fz, 1);
}
PPC_NATIVE_OVERRIDE_VOID(GXSetViewport, GX__SetViewport, (float l, float t, float w, float h, float nz, float fz), (l, t, w, h, nz, fz));

extern "C" void GX__GetViewportv(uint32_t oa) {
    // EGG::StateGX::GXSetViewport reads the current viewport unconditionally, and
    // every offscreen bake reaches it via its clear pass before building its own
    // projection, so arming the frustum-scale bypass here always beats the bake, including
    // RaceScene::createSubsystems's frame-boundary-less ones. Gated to one walk per GX frame to
    // skip the cross-TU call on repeats, while the first viewport read of each frame stays unthrottled.
    static int lastBypassFrame = -1;
    if (g_gameHooks.beforeOffscreenDraw && lastBypassFrame != g_gxFrameCount) {
        lastBypassFrame = g_gxFrameCount;
        g_gameHooks.beforeOffscreenDraw();
    }
    if (!oa) return; for(int i=0; i<6; ++i) WriteGuestFloat(oa + i*4, g_viewportState[i]);
}
PPC_NATIVE_OVERRIDE_VOID(GXGetViewportv, GX__GetViewportv, (uint32_t oa), (oa));

extern "C" void GX__SetZScaleOffset(float s, float o) {
    GxWorker::Run([s, o] { GXSetZScaleOffset(s, o); });
    try {
        const uint32_t gd = Memory::Read32(kGXDataPtrAddr);
        if (gd) {
            constexpr float kZ24Scale = 16777215.0f;
            Memory::WriteFloat32(gd + 0x55Cu, kZ24Scale * o);
            Memory::WriteFloat32(gd + 0x560u, 1.0f + kZ24Scale * s);
            Memory::Write32(gd + 0x5FCu, Memory::Read32(gd + 0x5FCu) | 0x10000000u);
        }
    } catch (const ::Memory::AccessViolation& e) { LogGxMemoryError("GXSetZScaleOffset", e); }
}
PPC_NATIVE_OVERRIDE_VOID(GXSetZScaleOffset, GX__SetZScaleOffset, (float s, float o), (s, o));

extern "C" void GX__SetScissorBoxOffset(int32_t xo, int32_t yo) {
    GxWorker::Run([xo, yo] { GXSetScissorBoxOffset(xo, yo); });
    try {
        const uint32_t gd = Memory::Read32(kGXDataPtrAddr);
        if (gd) Memory::Write16(gd + 2, 0);
    } catch (const ::Memory::AccessViolation& e) { LogGxMemoryError("GXSetScissorBoxOffset", e); }
}
PPC_NATIVE_OVERRIDE_VOID(GXSetScissorBoxOffset, GX__SetScissorBoxOffset, (int32_t xo, int32_t yo), (xo, yo));

// ============================================================================
// Scissor
// ============================================================================

extern "C" void GX__SetScissor(uint32_t l, uint32_t t, uint32_t w, uint32_t h) {
    g_scissorLeft=(int32_t)l; g_scissorTop=(int32_t)t; g_scissorWidth=(int32_t)w; g_scissorHeight=(int32_t)h;
    try { uint32_t gd=Memory::Read32(kGXDataPtrAddr); if(gd){
        uint32_t r148=Memory::Read32(gd+0x148), r14c=Memory::Read32(gd+0x14c);
        uint32_t sx=g_scissorLeft+0x156, sy=g_scissorTop+0x156, ex=sx+g_scissorWidth-1, ey=sy+g_scissorHeight-1;
        Memory::Write32(gd+0x148, ((sx<<12)&0x7ff000u)|(sy&0x7ffu)|(r148&0xff800800u));
        Memory::Write32(gd+0x14c, ((ex<<12)&0x7ff000u)|(ey&0x7ffu)|(r14c&0xff800800u));
        Memory::Write16(gd+2, 0);
    } } catch (const ::Memory::AccessViolation& e) { LogGxMemoryError("GXSetScissor", e); }
    // No viewport replay here: aurora recomputes viewport and scissor together
    // on every scissor change (set_logical_scissor -> apply_logical_render_state),
    // so re-issuing the current viewport would be duplicate work.
    GxWorker::Run([l, t, w, h] { GXSetScissor(l, t, w, h); });
}
PPC_NATIVE_OVERRIDE_VOID(GXSetScissor, GX__SetScissor, (uint32_t l, uint32_t t, uint32_t w, uint32_t h), (l, t, w, h));

// ============================================================================
// Projection
// ============================================================================

extern "C" void GX__SetProjection(uint32_t ma, uint32_t pt) {
    const auto mtx = GxStream::ReadBEF32Array<16>(GuestToHostPtr(ma, 64));
    GxWorker::Run([mtx, pt] { GXSetProjection(mtx.data(), static_cast<GXProjectionType>(pt)); });
    UpdateProjectionVectorFromMatrix(mtx.data(), static_cast<GXProjectionType>(pt));
}
PPC_NATIVE_OVERRIDE_VOID(GXSetProjection, GX__SetProjection, (uint32_t ma, uint32_t pt), (ma, pt));

extern "C" void GX__SetProjectionv(uint32_t pa) {
    const auto v = GxStream::ReadBEF32Array<7>(GuestToHostPtr(pa, 28));
    GXProjectionType pt=(v[0]!=0.f)?GX_ORTHOGRAPHIC:GX_PERSPECTIVE;
    float m[16]={0.f}; m[0]=v[1]; m[5]=v[3]; m[10]=v[5]; m[11]=v[6];
    if(pt==GX_PERSPECTIVE){ m[2]=v[2]; m[6]=v[4]; m[14]=-1.f; } else { m[3]=v[2]; m[7]=v[4]; m[15]=1.f; }
    GxWorker::Run([mtx = std::to_array(m), pt]() mutable { GXSetProjection(mtx.data(), pt); });
    UpdateProjectionVectorFromMatrix(m, pt);
}
PPC_NATIVE_OVERRIDE_VOID(GXSetProjectionv, GX__SetProjectionv, (uint32_t pa), (pa));

extern "C" void GX__GetProjectionv(uint32_t pa) {
    uint8_t* out = static_cast<uint8_t*>(GuestToHostPtr(pa, 28));
    for (int i = 0; i < 7; ++i) {
        BigEndian::WriteFloat32(out + i * sizeof(float), g_projectionVector[i]);
    }
}
PPC_NATIVE_OVERRIDE_VOID(GXGetProjectionv, GX__GetProjectionv, (uint32_t pa), (pa));

// ============================================================================
// Matrix Loading
// ============================================================================

static void RecordImmediateMtx(const std::array<float, 12>& mtx, uint32_t address, uint32_t rows, uint32_t cols) {
    WriteDisplayListData(GxCmd::GX_LOAD_XF_REG_CMD, 1);
    WriteDisplayListData(((rows * cols - 1) << 16) | address, 4);
    for (uint32_t row = 0; row < rows; ++row) {
        for (uint32_t col = 0; col < cols; ++col) {
            WriteDisplayListData(std::bit_cast<uint32_t>(mtx[row * 4 + col]), 4);
        }
    }
}

extern "C" void GX__LoadPosMtxImm(uint32_t ma, uint32_t id) {
    const void* raw = GuestToHostPtr(ma, 48);
    if (!raw) return;
    const auto mtx = GxStream::ReadBEF32Array<12>(raw);
    if (Netplay::Probe::current) Netplay::Probe::current->Position(mtx);
    if (IsDisplayListActive()) {
        RecordImmediateMtx(mtx, id * 4, 3, 4);
        return;
    }
    GxWorker::Run([mtx, id, raw] {
        GXLoadPosMtxImm(mtx.data(), id);
        GXSetPosMtxSource(id, raw);
    });
}
PPC_NATIVE_OVERRIDE_VOID(GXLoadPosMtxImm, GX__LoadPosMtxImm, (uint32_t ma, uint32_t id), (ma, id));

template <GXAttr Attr>
static void LoadIndexedMtx(uint16_t index, uint32_t id) {
    constexpr size_t words = Attr == GX_POS_MTX_ARRAY ? 12 : 9;
    const auto apply = [id, index](const std::array<float, words>& src, const void* raw) {
        if constexpr (Attr == GX_POS_MTX_ARRAY) {
            if (Netplay::Probe::current) Netplay::Probe::current->Position(src);
            GXLoadPosMtxImm(src.data(), id);
            if (g_hleGxState.matrixObject) {
                GXSetPosMtxObject(id, g_hleGxState.matrixObject, index);
            } else {
                GXSetPosMtxSource(id, raw);
            }
        } else {
            std::array<float, 12> mtx{};
            for (uint32_t row = 0; row < 3; ++row) {
                std::copy_n(src.data() + row * 3, 3, mtx.data() + row * 4);
            }
            GXLoadNrmMtxImm(mtx.data(), id);
        }
    };
    const auto source = [index](uint32_t base, uint32_t stride) {
        return base ? base + index * stride : 0u;
    };
    const auto read = [](uint32_t addr) -> const void* {
        constexpr size_t bytes = words * sizeof(float);
        if (!addr) return nullptr;
        if (const auto* raw = MemoryInline::GetPointerFast(addr, bytes)) return raw;
        return Memory::Contains(addr, bytes) ? GuestToHostPtr(addr, bytes) : nullptr;
    };
    const auto resolve = [=](uint32_t expected, const std::array<float, words>* snapshot) {
        const auto& array = g_hleGxState.vtxArray[Attr];
        const uint32_t actual = source(array.base, array.stride);
        if (!actual) return;
        if (snapshot && (actual == expected ||
                         CanonicalizeGxMainRamAddress(actual) == CanonicalizeGxMainRamAddress(expected))) {
            apply(*snapshot, read(actual));
        } else if (const void* raw = read(actual)) {
            apply(GxStream::ReadBEF32Array<words>(raw), raw);
        }
    };

    // snapshot known arrays before deferral. raw cp writes can rebind them in the queue.
    uint32_t base = 0, stride = 0;
    if (GxWorker::ShouldDefer() && ApiVtxArray(Attr, base, stride)) {
        const uint32_t addr = source(base, stride);
        if (const void* raw = read(addr)) {
            const auto snapshot = GxStream::ReadBEF32Array<words>(raw);
            GxWorker::Submit([=] { resolve(addr, &snapshot); });
            return;
        }
    }
    GxWorker::Run([=] { resolve(0, nullptr); });
}

extern "C" void GX__LoadPosMtxIndx(uint32_t mi, uint32_t id) {
    if (IsDisplayListActive()) {
        WriteDisplayListData(GX_LOAD_INDX_A, 1);
        WriteDisplayListData((mi << 16) | 0xb000u | ((id * 4) & 0xfffu), 4);
        return;
    }
    LoadIndexedMtx<GX_POS_MTX_ARRAY>(static_cast<uint16_t>(mi), id);
}
PPC_NATIVE_OVERRIDE_VOID(GXLoadPosMtxIndx, GX__LoadPosMtxIndx, (uint32_t mi, uint32_t id), (mi, id));

extern "C" void GX__LoadNrmMtxImm(uint32_t ma, uint32_t id) {
    const void* raw = GuestToHostPtr(ma, 44);
    if (!raw) return;
    const auto mtx = GxStream::ReadBEF32Array<11, 12>(raw);
    if (IsDisplayListActive()) {
        RecordImmediateMtx(mtx, 0x400 + id * 3, 3, 3);
        return;
    }
    GxWorker::Run([mtx, id] { GXLoadNrmMtxImm(mtx.data(), id); });
}
PPC_NATIVE_OVERRIDE_VOID(GXLoadNrmMtxImm, GX__LoadNrmMtxImm, (uint32_t ma, uint32_t id), (ma, id));

extern "C" void GX__LoadNrmMtxIndx3x3(uint32_t mi, uint32_t id) {
    if (IsDisplayListActive()) {
        WriteDisplayListData(GX_LOAD_INDX_B, 1);
        WriteDisplayListData((mi << 16) | 0x8000u | ((0x400 + id * 3) & 0xfffu), 4);
        return;
    }
    LoadIndexedMtx<GX_NRM_MTX_ARRAY>(static_cast<uint16_t>(mi), id);
}
PPC_NATIVE_OVERRIDE_VOID(GXLoadNrmMtxIndx3x3, GX__LoadNrmMtxIndx3x3, (uint32_t mi, uint32_t id), (mi, id));

extern "C" void GX__LoadTexMtxImm(uint32_t ma, uint32_t id, uint32_t t) {
    const bool threeRows = t == GX_MTX3x4;
    const void* raw = GuestToHostPtr(ma, threeRows ? 48 : 32);
    if (!raw) return;
    const auto mtx = threeRows ? GxStream::ReadBEF32Array<12>(raw) : GxStream::ReadBEF32Array<8, 12>(raw);
    if (IsDisplayListActive()) {
        const uint32_t address = id < GX_PTTEXMTX0 ? id * 4 : 0x500 + (id - GX_PTTEXMTX0) * 4;
        RecordImmediateMtx(mtx, address, threeRows ? 3 : 2, 4);
        return;
    }
    GxWorker::Run([mtx, id, t] { GXLoadTexMtxImm(mtx.data(), id, static_cast<GXTexMtxType>(t)); });
}
PPC_NATIVE_OVERRIDE_VOID(GXLoadTexMtxImm, GX__LoadTexMtxImm, (uint32_t ma, uint32_t id, uint32_t t), (ma, id, t));

extern "C" void GX__SetCurrentMtx(uint32_t id) {
    GX_DEFER_CALL(GX__SetCurrentMtx, id);
    GXSetCurrentMtx(id);
}
PPC_NATIVE_OVERRIDE_VOID(GXSetCurrentMtx, GX__SetCurrentMtx, (uint32_t id), (id));
