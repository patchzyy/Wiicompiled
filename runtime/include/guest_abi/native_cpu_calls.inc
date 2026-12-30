// native call catalog used by InvokeDirectCpu, by MAP.txt symbol; dispatch.h contains only the generic ABI machinery.
// Part of the guest ABI: translated shards bind these calls at compile time.
//
// This is a .inc, not a header: it has no includes of its own and references
// CpuContext, KnownTypedNativeCpuCall<> and KnownNativeCpuCall<>, all of which
// are declared above its single mid-file include site in dispatch.h. It
// cannot compile standalone and must never be included anywhere else.

extern "C" void nw4r__lyt__detail__DrawQuad(CpuContext* ctx);
extern "C" void nw4r__lyt__detail__DrawQuadMultiTex(CpuContext* ctx);

extern "C" void GX__SetVtxDesc(uint32_t a, uint32_t t);
extern "C" void GX__ClearVtxDesc();
extern "C" void GX__SetVtxAttrFmt(uint32_t vf, uint32_t a, uint32_t c, uint32_t t, uint32_t fr);
extern "C" void GX__SetTexCoordGen2(uint32_t dc, uint32_t f, uint32_t sp, uint32_t m, uint32_t n, uint32_t pm);
extern "C" void GX__SetNumTexGens(uint32_t n);
extern "C" void GX__DrawDone();
extern "C" void GX__Begin_HLE(uint32_t t, uint32_t vf, uint32_t nv);
extern "C" void GX__SetLineWidth(uint32_t width, uint32_t texOffsets);
extern "C" void GX__SetPointSize(uint32_t pointSize, uint32_t texOffsets);
extern "C" void GX__SetCullMode(uint32_t m);
extern "C" void GX__SetNumChans(uint32_t n);
extern "C" void GX__SetChanCtrl(uint32_t ch, uint32_t en, uint32_t as, uint32_t ms, uint32_t lm, uint32_t df, uint32_t af);
extern "C" void GX__InitTexObj(uint32_t oa, uint32_t da, uint32_t w, uint32_t h, uint32_t f, uint32_t ws, uint32_t wt, uint32_t m);
extern "C" void GX__InitTexObjLOD(uint32_t oa, uint32_t mif, uint32_t maf, float mil, float mal, float lb, uint32_t bc, uint32_t el, uint32_t ma);
extern "C" void GX__InvalidateTexAll();
extern "C" void GX__LoadTexObj(uint32_t oa, uint32_t tid);
extern "C" void GX__SetNumIndStages(uint32_t n);
extern "C" void GX__SetTevDirect(uint32_t s);
extern "C" void GX__SetTevColorIn(uint32_t s, uint32_t a, uint32_t b, uint32_t c, uint32_t d);
extern "C" void GX__SetTevAlphaIn(uint32_t s, uint32_t a, uint32_t b, uint32_t c, uint32_t d);
extern "C" void GX__SetTevColorOp(uint32_t s, uint32_t op, uint32_t b, uint32_t sc, uint32_t cl, uint32_t or_);
extern "C" void GX__SetTevAlphaOp(uint32_t s, uint32_t op, uint32_t b, uint32_t sc, uint32_t cl, uint32_t or_);
extern "C" void GX__SetTevColorS10(uint32_t id, uint32_t cp);
extern "C" void GX__SetTevKColor(uint32_t id, uint32_t cp);
extern "C" void GX__SetTevKColorSel(uint32_t s, uint32_t sel);
extern "C" void GX__SetTevKAlphaSel(uint32_t s, uint32_t sel);
extern "C" void GX__SetTevSwapMode(uint32_t s, uint32_t rs, uint32_t ts);
extern "C" void GX__SetTevSwapModeTable(uint32_t id, uint32_t r, uint32_t g, uint32_t b, uint32_t a);
extern "C" void GX__SetTevOrder(uint32_t s, uint32_t c, uint32_t m, uint32_t col);
extern "C" void GX__SetNumTevStages(uint32_t n);
extern "C" void GX__SetBlendMode(uint32_t t, uint32_t s, uint32_t d, uint32_t op);
extern "C" void GX__LoadPosMtxImm(uint32_t ma, uint32_t id);
extern "C" void GX__SetCurrentMtx(uint32_t id);
extern "C" void GX__SetArray(uint32_t a, uint32_t ba, uint32_t str);
extern "C" void GX__SetCoPlanar(uint32_t en);
extern "C" void GX__SetAlphaCompare(uint32_t c0, uint32_t r0, uint32_t op, uint32_t c1, uint32_t r1);
extern "C" void GX__SetColorUpdate(uint32_t en);
extern "C" void GX__SetAlphaUpdate(uint32_t en);
extern "C" void GX__SetZMode(uint32_t ce, uint32_t f, uint32_t ue);
extern "C" void GX__SetZCompLoc(uint32_t bt);
extern "C" void GX__SetDither(uint32_t d);
extern "C" void GX__LoadPosMtxIndx(uint32_t mi, uint32_t id);
extern "C" void GX__LoadNrmMtxImm(uint32_t ma, uint32_t id);
extern "C" void GX__LoadNrmMtxIndx3x3(uint32_t mi, uint32_t id);
extern "C" void GX__LoadTexMtxImm(uint32_t ma, uint32_t id, uint32_t t);
extern "C" void GX__SetClipMode(uint32_t m);
extern "C" int32_t OS__DisableInterrupts();
extern "C" int32_t OS__EnableInterrupts();
extern "C" int32_t OS__RestoreInterrupts(int32_t level);

// keyed by the game's own addresses, so only translated code sees them;
// runtime calls resolve through the registry.
#if defined(MKW_TRANSLATED_CODE)

#define MKW_KNOWN_TYPED_NATIVE(symbol, fn, ...) \
template <> struct KnownTypedNativeCpuCall<GUEST_ADDRESS_OF(#symbol)> { \
    static constexpr bool kAvailable = true; \
    static void Invoke(CpuContext* cpu) { (void)cpu; fn(__VA_ARGS__); } \
}

MKW_KNOWN_TYPED_NATIVE(GXSetTexCoordGen2, GX__SetTexCoordGen2, cpu->gpr[3], cpu->gpr[4], cpu->gpr[5], cpu->gpr[6], cpu->gpr[7], cpu->gpr[8]);
MKW_KNOWN_TYPED_NATIVE(GXDrawDone, GX__DrawDone);
MKW_KNOWN_TYPED_NATIVE(GXBegin, GX__Begin_HLE, cpu->gpr[3], cpu->gpr[4], cpu->gpr[5]);
MKW_KNOWN_TYPED_NATIVE(GXInitTexObj, GX__InitTexObj, cpu->gpr[3], cpu->gpr[4], cpu->gpr[5], cpu->gpr[6], cpu->gpr[7], cpu->gpr[8], cpu->gpr[9], cpu->gpr[10]);
MKW_KNOWN_TYPED_NATIVE(GXInitTexObjLOD, GX__InitTexObjLOD, cpu->gpr[3], cpu->gpr[4], cpu->gpr[5], static_cast<float>(cpu->fpr[1].d), static_cast<float>(cpu->fpr[2].d), static_cast<float>(cpu->fpr[3].d), cpu->gpr[6], cpu->gpr[7], cpu->gpr[8]);
MKW_KNOWN_TYPED_NATIVE(GXLoadTexObj, GX__LoadTexObj, cpu->gpr[3], cpu->gpr[4]);

#undef MKW_KNOWN_TYPED_NATIVE

// GX setters that never touch CpuContext and never re-enter guest code: each either records
// itself for the GX worker (ring backpressure waits without servicing guest callbacks) or applies
// host-side GX state directly. They skip the r14-r31 guard and the context scope. DrawDone and
// Begin service guest callbacks, and InitTexObj, InitTexObjLOD, LoadTexObj and SetTexCoordGen2
// read TryGetCpuContext on diagnostic paths, so those stay guarded above.
#define MKW_KNOWN_PURE_TYPED_NATIVE(symbol, fn, ...) \
template <> struct KnownTypedNativeCpuCall<GUEST_ADDRESS_OF(#symbol)> { \
    static constexpr bool kAvailable = true; \
    static constexpr bool kPure = true; \
    static constexpr auto Entry = &fn; \
    static void Invoke(CpuContext* cpu) { (void)cpu; fn(__VA_ARGS__); } \
}

MKW_KNOWN_PURE_TYPED_NATIVE(GXSetVtxDesc, GX__SetVtxDesc, cpu->gpr[3], cpu->gpr[4]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXClearVtxDesc, GX__ClearVtxDesc);
MKW_KNOWN_PURE_TYPED_NATIVE(GXSetVtxAttrFmt, GX__SetVtxAttrFmt, cpu->gpr[3], cpu->gpr[4], cpu->gpr[5], cpu->gpr[6], cpu->gpr[7]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXSetNumTexGens, GX__SetNumTexGens, cpu->gpr[3]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXSetLineWidth, GX__SetLineWidth, cpu->gpr[3], cpu->gpr[4]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXSetPointSize, GX__SetPointSize, cpu->gpr[3], cpu->gpr[4]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXSetCullMode, GX__SetCullMode, cpu->gpr[3]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXSetNumChans, GX__SetNumChans, cpu->gpr[3]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXSetChanCtrl, GX__SetChanCtrl, cpu->gpr[3], cpu->gpr[4], cpu->gpr[5], cpu->gpr[6], cpu->gpr[7], cpu->gpr[8], cpu->gpr[9]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXInvalidateTexAll, GX__InvalidateTexAll);
MKW_KNOWN_PURE_TYPED_NATIVE(GXSetNumIndStages, GX__SetNumIndStages, cpu->gpr[3]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXSetTevDirect, GX__SetTevDirect, cpu->gpr[3]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXSetTevColorIn, GX__SetTevColorIn, cpu->gpr[3], cpu->gpr[4], cpu->gpr[5], cpu->gpr[6], cpu->gpr[7]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXSetTevAlphaIn, GX__SetTevAlphaIn, cpu->gpr[3], cpu->gpr[4], cpu->gpr[5], cpu->gpr[6], cpu->gpr[7]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXSetTevColorOp, GX__SetTevColorOp, cpu->gpr[3], cpu->gpr[4], cpu->gpr[5], cpu->gpr[6], cpu->gpr[7], cpu->gpr[8]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXSetTevAlphaOp, GX__SetTevAlphaOp, cpu->gpr[3], cpu->gpr[4], cpu->gpr[5], cpu->gpr[6], cpu->gpr[7], cpu->gpr[8]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXSetTevColorS10, GX__SetTevColorS10, cpu->gpr[3], cpu->gpr[4]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXSetTevKColor, GX__SetTevKColor, cpu->gpr[3], cpu->gpr[4]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXSetTevKColorSel, GX__SetTevKColorSel, cpu->gpr[3], cpu->gpr[4]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXSetTevKAlphaSel, GX__SetTevKAlphaSel, cpu->gpr[3], cpu->gpr[4]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXSetTevSwapMode, GX__SetTevSwapMode, cpu->gpr[3], cpu->gpr[4], cpu->gpr[5]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXSetTevSwapModeTable, GX__SetTevSwapModeTable, cpu->gpr[3], cpu->gpr[4], cpu->gpr[5], cpu->gpr[6], cpu->gpr[7]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXSetTevOrder, GX__SetTevOrder, cpu->gpr[3], cpu->gpr[4], cpu->gpr[5], cpu->gpr[6]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXSetNumTevStages, GX__SetNumTevStages, cpu->gpr[3]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXSetBlendMode, GX__SetBlendMode, cpu->gpr[3], cpu->gpr[4], cpu->gpr[5], cpu->gpr[6]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXLoadPosMtxImm, GX__LoadPosMtxImm, cpu->gpr[3], cpu->gpr[4]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXSetCurrentMtx, GX__SetCurrentMtx, cpu->gpr[3]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXSetArray, GX__SetArray, cpu->gpr[3], cpu->gpr[4], cpu->gpr[5]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXSetCoPlanar, GX__SetCoPlanar, cpu->gpr[3]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXSetAlphaCompare, GX__SetAlphaCompare, cpu->gpr[3], cpu->gpr[4], cpu->gpr[5], cpu->gpr[6], cpu->gpr[7]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXSetColorUpdate, GX__SetColorUpdate, cpu->gpr[3]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXSetAlphaUpdate, GX__SetAlphaUpdate, cpu->gpr[3]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXSetZMode, GX__SetZMode, cpu->gpr[3], cpu->gpr[4], cpu->gpr[5]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXSetZCompLoc, GX__SetZCompLoc, cpu->gpr[3]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXSetDither, GX__SetDither, cpu->gpr[3]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXLoadPosMtxIndx, GX__LoadPosMtxIndx, cpu->gpr[3], cpu->gpr[4]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXLoadNrmMtxImm, GX__LoadNrmMtxImm, cpu->gpr[3], cpu->gpr[4]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXLoadNrmMtxIndx3x3, GX__LoadNrmMtxIndx3x3, cpu->gpr[3], cpu->gpr[4]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXLoadTexMtxImm, GX__LoadTexMtxImm, cpu->gpr[3], cpu->gpr[4], cpu->gpr[5]);
MKW_KNOWN_PURE_TYPED_NATIVE(GXSetClipMode, GX__SetClipMode, cpu->gpr[3]);

#undef MKW_KNOWN_PURE_TYPED_NATIVE

// Natives that neither touch CpuContext nor re-enter guest code: no register guard or context scope.
// A completion that waited for these to unmask interrupts runs after them, on its own register file.
#define MKW_KNOWN_PURE_TYPED_NATIVE_R3(symbol, fn, ...) \
template <> struct KnownTypedNativeCpuCall<GUEST_ADDRESS_OF(#symbol)> { \
    static constexpr bool kAvailable = true; \
    static constexpr bool kPure = true; \
    static constexpr bool kSetsInterrupts = true; \
    static constexpr auto Entry = &fn; \
    static void Invoke(CpuContext* cpu) { \
        cpu->gpr[3] = static_cast<uint32_t>(fn(__VA_ARGS__)); \
        if (GuestCallbacks::InterruptServiceDue()) GuestCallbacks::ServiceEnabledInterrupts(); \
    } \
}

MKW_KNOWN_PURE_TYPED_NATIVE_R3(OSDisableInterrupts, OS__DisableInterrupts);
MKW_KNOWN_PURE_TYPED_NATIVE_R3(OSEnableInterrupts, OS__EnableInterrupts);
MKW_KNOWN_PURE_TYPED_NATIVE_R3(OSRestoreInterrupts, OS__RestoreInterrupts, static_cast<int32_t>(cpu->gpr[3]));

#undef MKW_KNOWN_PURE_TYPED_NATIVE_R3

#define MKW_KNOWN_NATIVE_CPU_CALL(symbol, fn) \
template <> struct KnownNativeCpuCall<GUEST_ADDRESS_OF(#symbol)> { \
    static constexpr bool kAvailable = true; \
    static constexpr uint32_t kNonvolatileFprWriteMask = 0; \
    static constexpr void (*Entry)(CpuContext*) = &fn; \
}

MKW_KNOWN_NATIVE_CPU_CALL(nw4r::lyt::detail::DrawQuad, nw4r__lyt__detail__DrawQuad);
MKW_KNOWN_NATIVE_CPU_CALL(nw4r::lyt::detail::DrawQuadMultiTex, nw4r__lyt__detail__DrawQuadMultiTex);

#undef MKW_KNOWN_NATIVE_CPU_CALL

#endif
