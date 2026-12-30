#include "gx_test_common.hpp"
#include "../src/hle/gx/gx_internal.h"
#include "isa/big_endian.h"

#include <bit>

// Keep the production loaders and metadata writers, without a guest dispatch registry.
#undef PPC_NATIVE_OVERRIDE
#undef PPC_NATIVE_OVERRIDE_VOID
#define PPC_NATIVE_OVERRIDE(...)
#define PPC_NATIVE_OVERRIDE_VOID(...)
#include "../src/hle/gx/gx_utils.cpp"
#include "../src/hle/gx/gx_objects.cpp"
#include "../src/hle/gx/gx_texture.cpp"
#include "gx_texture_binding_support/runtime_seams.h"

GxDisplayListState g_dlRecordState{};
static std::vector<uint8_t> recordedBytes;

void WriteDisplayListData(uint32_t value, uint32_t size) {
    while (size) recordedBytes.push_back(static_cast<uint8_t>(value >> (8 * --size)));
}

namespace {
constexpr uint32_t kObject = 0x80001000;
constexpr uint32_t kOtherObject = kObject + 32;
constexpr uint32_t kPixels = 0x80010000;
constexpr uint32_t kOtherPixels = kPixels + 4096;
constexpr uint32_t kGuestGxData = 0x80003000;

class RuntimeTextureBindingTest : public GXFifoTest {
protected:
    void SetUp() override {
        GXFifoTest::SetUp();
        AuroraSetGxProducerThread();
        GxWorker::detail::g_active = false;
        GxWorker::detail::t_inlineDepth = 0;
        GxWorker::detail::t_onWorker = false;
        TextureBindingTest::memory.fill(0);
        TextureBindingTest::unreadableObject = 0;
        TextureBindingTest::unreadableObjectAccesses = 0;
        TextureBindingTest::rangeChecks = 0;
        TextureBindingTest::retiredRanges.clear();
        InvalidateTexObjLoads();
        // The production table never erases slots; reset its memo before fixture teardown.
        g_texObjSlotMemo = nullptr;
        g_texObjSlotMemoAddr = 0;
        g_texObjIntervals.clear();
        g_texObjIntervalsPending.clear();
        g_texObjIntervalsRebuildAll = true;
        g_TexObjMeta.clear();
        g_TlutObjMeta.clear();
        g_HostTlutObjMap.clear();
        g_tlutObjBoundsDirty = true;
        Memory::Write32(kGXDataPtrAddr, kGuestGxData);
    }

    void TearDown() override {
        GxWorker::Sync();
        GxWorker::detail::g_active = false;
        g_texObjSlotMemo = nullptr;
        g_texObjSlotMemoAddr = 0;
        g_texObjIntervals.clear();
        g_texObjIntervalsPending.clear();
        g_TexObjMeta.clear();
        g_HostTlutObjMap.clear();
        GXFifoTest::TearDown();
    }

    void Init(uint32_t object = kObject, uint32_t pixels = kPixels, uint32_t format = GX_TF_RGBA8) {
        if (IsPaletteTexFormat(format)) {
            GX__InitTexObjCI(object, pixels, 8, 8, format, GX_REPEAT, GX_CLAMP, 0, 0);
        } else {
            GX__InitTexObj(object, pixels, 8, 8, format, GX_REPEAT, GX_CLAMP, 0);
        }
    }

    void Load(uint32_t object = kObject, uint32_t map = 0) { GX__LoadTexObj(object, map); }

    void Warm(uint32_t object = kObject, uint32_t map = 0) {
        Load(object, map);
        GxWorker::Sync();
        EnsureTexObjIntervalsLocked();
        capture_fifo();
    }

    void ExpectFast(uint32_t object = kObject, uint32_t map = 0) {
        const auto checks = TextureBindingTest::rangeChecks;
        Load(object, map);
        GxWorker::Sync();
        EXPECT_EQ(TextureBindingTest::rangeChecks, checks);
        EXPECT_TRUE(g_texObjIntervalsPending.empty());
    }

    void ExpectFull(uint32_t object = kObject, uint32_t map = 0) {
        const auto checks = TextureBindingTest::rangeChecks;
        Load(object, map);
        GxWorker::Sync();
        EXPECT_GT(TextureBindingTest::rangeChecks, checks);
    }
};

TEST_F(RuntimeTextureBindingTest, RepeatedBindingSkipsMetadataAndExistingHostLoad) {
    Init();
    Warm();
    Memory::Write32(kGuestGxData + 0x5FC, 0x20);
    Memory::Write16(kGuestGxData + 2, 0x1234);
    ExpectFast();
    EXPECT_TRUE(capture_fifo().empty());
    EXPECT_EQ(Memory::Read32(kGuestGxData + 0x5FC), 0x21u);
    EXPECT_EQ(Memory::Read16(kGuestGxData + 2), 0);
}

TEST_F(RuntimeTextureBindingTest, AlternatingObjectsAndMapsStillEmitRequiredBindings) {
    Init();
    Init(kOtherObject, kOtherPixels);
    Warm();
    Warm(kOtherObject, 1);
    ExpectFast(kObject, 1);
    auto bytes = capture_fifo();
    ASSERT_FALSE(bytes.empty());
    decode_fifo(bytes);
    EXPECT_EQ(gxState().loadedTextures[1].data, GuestToHostPtr(kPixels));
    ExpectFast(kOtherObject, 0);
    bytes = capture_fifo();
    ASSERT_FALSE(bytes.empty());
    decode_fifo(bytes);
    EXPECT_EQ(gxState().loadedTextures[0].data, GuestToHostPtr(kOtherPixels));
}

TEST_F(RuntimeTextureBindingTest, LoadsStampGuestRegistersBeforeTheWorkerAndKeepMapChangesFast) {
    Init();
    const auto initial = CaptureTexObjBytes(kObject);
    Warm();
    Memory::Write32(kOtherObject, 0x00123456u);
    Memory::Write32(kOtherObject + 4, 0x00654321u);
    GxWorker::detail::g_active = true;
    const auto checks = TextureBindingTest::rangeChecks;
    GX__LoadTexObjPreLoaded(kObject, kOtherObject, 7);
    auto expected = initial;
    expected[0] = 0xa3;
    expected[4] = 0xa7;
    expected[8] = 0xab;
    expected[12] = 0xb7;
    EXPECT_EQ(CaptureTexObjBytes(kObject), expected);
    EXPECT_EQ(Memory::Read32(kOtherObject), 0xaf123456u);
    EXPECT_EQ(Memory::Read32(kOtherObject + 4), 0xb3654321u);
    EXPECT_EQ(Memory::Read32(kGuestGxData + 0x564 + 7 * 4), Memory::Read32(kObject + 8));
    EXPECT_EQ(Memory::Read32(kGuestGxData + 0x584 + 7 * 4), Memory::Read32(kObject));
    GxWorker::Sync();
    EXPECT_EQ(TextureBindingTest::rangeChecks, checks);
    ExpectFast(kObject, 1);
    EXPECT_EQ(Memory::Read8(kObject + 12), 0x95u);
    EXPECT_EQ(Memory::Read32(kGuestGxData + 0x564 + 4), Memory::Read32(kObject + 8));
    EXPECT_EQ(Memory::Read32(kGuestGxData + 0x584 + 4), Memory::Read32(kObject));
}

TEST_F(RuntimeTextureBindingTest, BindOnlyAndFullPathsEmitIdenticalPackets) {
    for (uint32_t format : {GX_TF_I4, GX_TF_RGBA8, GX_TF_CMPR, GX_TF_Z8, GX_TF_Z16, GX_TF_Z24X8}) {
        Init(kObject, kPixels, format);
        // Include values the full path has to sanitize before memoizing them.
        Memory::Write32(kObject, Memory::Read32(kObject) | 3u | (3u << 19));
        Memory::Write32(kObject + 4, 0xFFFF);
        Warm();
        g_boundTexMaps[2] = {};
        ExpectFast(kObject, 2);
        const auto fast = capture_fifo();
        ASSERT_FALSE(fast.empty());
        g_boundTexMaps[2] = {};
        g_TexObjMeta.at(kObject).validatedLoad.Invalidate();
        ExpectFull(kObject, 2);
        EXPECT_EQ(capture_fifo(), fast) << format;
    }
}

TEST_F(RuntimeTextureBindingTest, EverySnapshotByteParticipatesInValidation) {
    Init();
    Warm();
    const auto original = CaptureTexObjBytes(kObject);
    for (uint32_t offset = 0; offset < original.size(); ++offset) {
        {
            TexObjSnapshotScope before(kObject, original);
            ASSERT_NE(TryGetValidatedTexObjSlot(kObject), nullptr) << offset;
        }
        const uint8_t changed = original[offset] ^ 0x80;
        Memory::Write8(kObject + offset, changed);
        const auto snapshot = CaptureTexObjBytes(kObject);
        TexObjSnapshotScope scope(kObject, snapshot);
        EXPECT_EQ(TryGetValidatedTexObjSlot(kObject), nullptr) << offset;
        Memory::Write8(kObject + offset, original[offset]);
        // Re-arm through a real successful load, using the original bytes.
        {
            TexObjSnapshotScope restored(kObject, original);
            LoadTexObjImpl(kObject, 0);
        }
    }
}

TEST_F(RuntimeTextureBindingTest, GetterCannotValidateAnotherSnapshot) {
    Init();
    Warm();
    auto newer = CaptureTexObjBytes(kObject);
    newer[0x1C] ^= 1;
    Memory::Write8(kObject + 0x1C, newer[0x1C]);
    GX__GetTexObjAll(kObject, 0, 0, 0, 0, 0, 0, 0);
    ExpectFull();
    Warm();
    ExpectFast();
}

TEST_F(RuntimeTextureBindingTest, LodSetterClampsEachFieldBeforePacking) {
    Init();
    Memory::Write32(kObject, Memory::Read32(kObject) | 0x60000u);
    GX__InitTexObjLOD(kObject, GX_LINEAR, GX_LINEAR, 12.0f, 1.5f, 4.0f, 1, 1, GX_ANISO_2);
    EXPECT_EQ(Memory::Read32(kObject + 4), 0x18a0u);
    EXPECT_EQ(Memory::Read32(kObject), 0x280091u | (127u << 9));

    GX__InitTexObjLOD(kObject, GX_NEAR, GX_NEAR, -1.0f, 12.0f, -5.0f, 0, 0, GX_ANISO_1);
    EXPECT_EQ(Memory::Read32(kObject + 4), 0xa000u);
    EXPECT_EQ(Memory::Read32(kObject), 0x101u | (128u << 9));
    GX__InitTexObjLODBias(kObject, 4.0f);
    EXPECT_EQ(Memory::Read32(kObject), 0x101u | (127u << 9));
}

TEST_F(RuntimeTextureBindingTest, FilterSettersMatchSdkConversionAndMagnificationBits) {
    Init();
    GX__InitTexObjLOD(kObject, 6, GX_LIN_MIP_NEAR, 0, 0, 0, 2, 1, GX_ANISO_1);
    EXPECT_EQ(Memory::Read32(kObject) & 0x2000f0u, 0u);
    Load();
    decode_fifo(capture_fifo());
    EXPECT_EQ(gxState().loadedTextures[0].min_filter(), GX_NEAR);
    EXPECT_EQ(gxState().loadedTextures[0].mag_filter(), GX_NEAR);
    EXPECT_FALSE(gxState().loadedTextures[0].bias_clamp());

    GX__InitTexObjFilter(kObject, 7, GX_LINEAR);
    EXPECT_EQ(Memory::Read32(kObject) & 0xf0u, 0x10u);
    Load();
    decode_fifo(capture_fifo());
    EXPECT_EQ(gxState().loadedTextures[0].min_filter(), GX_NEAR);
    EXPECT_EQ(gxState().loadedTextures[0].mag_filter(), GX_LINEAR);
}

TEST_F(RuntimeTextureBindingTest, GetterReadsGuestLodWithoutChangingClampedHostSampler) {
    constexpr uint32_t lodOutput = kGuestGxData + 0x600;
    const auto getMaxLod = [&] {
        GX__GetTexObjLODAll(kObject, 0, 0, 0, lodOutput, 0, 0, 0, 0);
        return std::bit_cast<float>(Memory::Read32(lodOutput));
    };

    Init();
    Memory::Write32(kObject + 4, 0x5000);
    Warm();
    ASSERT_EQ(g_TexObjMeta.at(kObject).maxLod, 3.0f);
    ASSERT_EQ(getMaxLod(), 5.0f);
    Memory::Write32(kObject + 4, 0x3000);
    ASSERT_EQ(getMaxLod(), 3.0f);
    Memory::Write32(kObject + 4, 0x5000);

    ExpectFast();
    EXPECT_TRUE(capture_fifo().empty());
    EXPECT_EQ(getMaxLod(), 5.0f);
    EXPECT_EQ(g_TexObjMeta.at(kObject).maxLod, 3.0f);
}

TEST_F(RuntimeTextureBindingTest, ImageRegisterControlsUploadWhileGetterReportsSdkFormat) {
    Init(kObject, kPixels, GX_TF_I4);
    Warm();
    Memory::Write32(kObject + 8, Memory::Read32(kObject + 8) | (GX_TF_RGB565 << 20));
    ExpectFull();
    decode_fifo(capture_fifo());
    EXPECT_EQ(gxState().loadedTextures[0].format(), GX_TF_RGB565);
    EnsureTexObjIntervalsLocked();
    EXPECT_EQ(g_TexObjMeta.at(kObject).indexedSize, 128u);
    GX__GetTexObjAll(kObject, 0, 0, 0, kOtherObject, 0, 0, 0);
    EXPECT_EQ(Memory::Read32(kOtherObject), GX_TF_I4);
    ExpectFast();
}

TEST_F(RuntimeTextureBindingTest, MipFilterControlsUploadIndependentlyOfSdkFlag) {
    for (uint32_t flag : {0u, 1u}) {
        SCOPED_TRACE(flag);
        GX__InitTexObj(kObject, kPixels, 8, 8, GX_TF_RGBA8, GX_REPEAT, GX_CLAMP, flag);
        GX__InitTexObjLOD(kObject, GX_LIN_MIP_LIN, GX_LINEAR, 0, 2, 0, 0, 1, GX_ANISO_1);
        Load();
        decode_fifo(capture_fifo());
        EXPECT_EQ(gxState().loadedTextures[0].mip_count(), 3u);
        MarkTexObjsDirtyForRange(kPixels + 383, 1);
        EXPECT_TRUE(g_TexObjMeta.at(kObject).needsUpload);
        Warm();

        GX__InitTexObjFilter(kObject, GX_LINEAR, GX_LINEAR);
        Load();
        decode_fifo(capture_fifo());
        EXPECT_EQ(gxState().loadedTextures[0].mip_count(), 1u);
        MarkTexObjsDirtyForRange(kPixels + 256, 1);
        EXPECT_FALSE(g_TexObjMeta.at(kObject).needsUpload);
        GX__GetTexObjAll(kObject, 0, 0, 0, 0, 0, 0, kOtherObject);
        EXPECT_EQ(Memory::Read8(kOtherObject), flag);
        ExpectFast();
    }
}

TEST_F(RuntimeTextureBindingTest, ChangingMipCountInvalidatesTheUploadedChain) {
    GX__InitTexObj(kObject, kPixels, 8, 8, GX_TF_RGBA8, GX_REPEAT, GX_CLAMP, 1);
    Load();
    decode_fifo(capture_fifo());
    const auto original = gxState().loadedTextures[0];
    ASSERT_EQ(original.mip_count(), 4u);

    GX__InitTexObjLOD(kObject, GX_LIN_MIP_LIN, GX_LINEAR, 0, 1, 0, 0, 1, GX_ANISO_1);
    Load();
    decode_fifo(capture_fifo());
    const auto& loaded = gxState().loadedTextures[0];
    EXPECT_EQ(loaded.mip_count(), 2u);
    EXPECT_TRUE(loaded.texObjId != original.texObjId || loaded.texDataVersion != original.texDataVersion);
}

TEST_F(RuntimeTextureBindingTest, SamplerChangesInvalidateResolvedBindingsOnlyWhenValuesChange) {
    Init();
    Load();
    decode_fifo(capture_fifo());
    const auto& loaded = gxState().loadedTextures[0];
    auto version = loaded.texDataVersion;
    const auto checkChange = [&] {
        Load();
        decode_fifo(capture_fifo());
        EXPECT_NE(loaded.texDataVersion, version);
        version = loaded.texDataVersion;
    };
    GX__InitTexObjWrapMode(kObject, GX_MIRROR, GX_REPEAT);
    checkChange();
    GX__InitTexObjFilter(kObject, GX_NEAR, GX_LINEAR);
    checkChange();
    GX__InitTexObjLODBias(kObject, 0.5f);
    checkChange();
    GX__InitTexObjLODBias(kObject, 0.5f);
    Load();
    EXPECT_TRUE(capture_fifo().empty());
}

TEST_F(RuntimeTextureBindingTest, SwitchingPreloadedPalettesInvalidatesTheResolvedTexture) {
    GX__InitTlutObj(kOtherObject, kOtherPixels, GX_TL_RGB565, 256);
    GX__InitTlutObj(kOtherObject + 12, kOtherPixels + 512, GX_TL_RGB5A3, 256);
    GX__LoadTlut(kOtherObject, 0);
    GX__LoadTlut(kOtherObject + 12, 1);
    Init(kObject, kPixels, GX_TF_C8);
    Load();
    decode_fifo(capture_fifo());
    const auto& loaded = gxState().loadedTextures[0];
    ASSERT_EQ(loaded.tlut, GX_TLUT0);
    const auto version = loaded.texDataVersion;
    GX__InitTexObjTlut(kObject, 1);
    Load();
    decode_fifo(capture_fifo());
    EXPECT_EQ(loaded.tlut, GX_TLUT1);
    EXPECT_NE(loaded.texDataVersion, version);
    GX__InitTexObjTlut(kObject, 1);
    Load();
    EXPECT_TRUE(capture_fifo().empty());
}

TEST_F(RuntimeTextureBindingTest, ReinitializedIndexedTexturesKeepNearestMipSelection) {
    for (uint32_t format : {GX_TF_C4, GX_TF_C8, GX_TF_C14X2}) {
        for (int pass = 0; pass < 2; ++pass) {
            GX__InitTexObjCI(kObject, kPixels, 8, 8, format, GX_REPEAT, GX_CLAMP, 1, 16);
            Load();
            decode_fifo(capture_fifo());
            const auto& loaded = gxState().loadedTextures[0];
            EXPECT_EQ(loaded.min_filter(), GX_LIN_MIP_NEAR);
            EXPECT_EQ(loaded.mip_count(), 4u);
            EXPECT_EQ(loaded.tlut, 16u);
        }
    }
}

TEST_F(RuntimeTextureBindingTest, ProducerBacklogUsesExecutedBytes) {
    Init();
    Warm();
    const auto oldBytes = CaptureTexObjBytes(kObject);
    GxWorker::detail::g_active = true;
    Load(kObject, 1);
    Memory::Write32(kObject + 0x0C, CanonicalizeGxMainRamAddress(kOtherPixels) >> 5);
    Load(kObject, 2);
    // Producer has already moved on again before either queued load executes.
    Memory::Write32(kObject + 0x0C, BigEndian::Read32(oldBytes.data() + 0x0C));
    GxWorker::Sync();
    auto bytes = capture_fifo();
    decode_fifo(bytes);
    EXPECT_EQ(gxState().loadedTextures[1].data, GuestToHostPtr(kPixels));
    EXPECT_EQ(gxState().loadedTextures[2].data, GuestToHostPtr(kOtherPixels));
    EXPECT_EQ(g_TexObjMeta.at(kObject).dataAddr, CanonicalizeGxMainRamAddress(kOtherPixels));
    ExpectFull(kObject, 2);
    Warm(kObject, 2);
    ExpectFast(kObject, 2);
}

TEST_F(RuntimeTextureBindingTest, MetadataAndHostWritersRequireFullLoad) {
    Init();
    Warm();
    GX__InitTexObjLOD(kObject, GX_NEAR, GX_LINEAR, 0, 0, 0.5f, 1, 0, GX_ANISO_2);
    ExpectFull();
    Warm();
    GX__InitTexObjWrapMode(kObject, GX_MIRROR, GX_REPEAT);
    ExpectFull();
    Warm();
    GX__InitTexObjTlut(kObject, 3);
    ExpectFull();
    Warm();
    GX__InitTexObjFilter(kObject, GX_LINEAR, GX_NEAR);
    ExpectFull();
    Warm();
    GX__InitTexObjLODBias(kObject, -0.5f);
    ExpectFull();
    Warm();
    GX__InitTexObjUserData(kObject, kOtherPixels);
    ExpectFull();
    Warm();
    // Even an identical descriptor receives a new host texture identity.
    Init();
    ExpectFull();
    EXPECT_FALSE(capture_fifo().empty());
    Warm();
    auto& meta = GetTexObjMeta(kObject);
    meta.wrapT = GX_MIRROR;
    ExpectFull();
}

TEST_F(RuntimeTextureBindingTest, PixelDmaBetweenQueuedLoadsCannotBeSkipped) {
    Init();
    Warm();
    const auto* host = TryGetHostTexObj(kObject);
    const auto oldVersion = reinterpret_cast<const GXTexObj_*>(host)->texDataVersion;
    GxWorker::detail::g_active = true;
    Load(kObject, 1);
    GxNotifyGuestRamDmaWrite(kPixels, 256);
    Load(kObject, 1);
    GxWorker::Sync();
    EXPECT_FALSE(g_TexObjMeta.at(kObject).needsUpload);
    EXPECT_GT(reinterpret_cast<const GXTexObj_*>(host)->texDataVersion, oldVersion);
    EXPECT_EQ(TextureBindingTest::retiredRanges.size(), 1u);
    auto bytes = capture_fifo();
    decode_fifo(bytes);
    EXPECT_GT(gxState().loadedTextures[1].texDataVersion, oldVersion);
}

TEST_F(RuntimeTextureBindingTest, PixelDmaRequiresRebindingEachLoadedMap) {
    Init();
    for (uint32_t map : {0u, 1u, 2u}) {
        Load(kObject, map);
    }
    decode_fifo(capture_fifo());
    const auto oldVersion = gxState().loadedTextures[0].texDataVersion;
    ASSERT_NE(oldVersion, 0u);
    ASSERT_EQ(gxState().loadedTextures[1].texDataVersion, oldVersion);
    ASSERT_EQ(gxState().loadedTextures[2].texDataVersion, oldVersion);

    GxWorker::detail::g_active = true;
    GxNotifyGuestRamDmaWrite(kPixels, 256);
    ExpectFull(kObject, 0);
    decode_fifo(capture_fifo());
    const auto newVersion = gxState().loadedTextures[0].texDataVersion;
    ASSERT_GT(newVersion, oldVersion);
    ASSERT_FALSE(g_TexObjMeta.at(kObject).needsUpload);
    ASSERT_EQ(TextureBindingTest::retiredRanges.size(), 1u);
    EnsureTexObjIntervalsLocked();

    ExpectFast(kObject, 1);
    auto bytes = capture_fifo();
    EXPECT_FALSE(bytes.empty());
    if (!bytes.empty()) {
        decode_fifo(bytes);
    }
    EXPECT_EQ(gxState().loadedTextures[1].texDataVersion, newVersion);
    ExpectFast(kObject, 1);
    EXPECT_TRUE(capture_fifo().empty());

    g_TexObjMeta.at(kObject).validatedLoad.Invalidate();
    ExpectFull(kObject, 2);
    bytes = capture_fifo();
    EXPECT_FALSE(bytes.empty());
    if (!bytes.empty()) {
        decode_fifo(bytes);
    }
    EXPECT_EQ(gxState().loadedTextures[2].texDataVersion, newVersion);
}

TEST_F(RuntimeTextureBindingTest, HostReinitializationRequiresRebindingOtherMaps) {
    Init();
    Load();
    Load(kObject, 1);
    decode_fifo(capture_fifo());
    const auto oldId = gxState().loadedTextures[1].texObjId;
    const auto oldVersion = gxState().loadedTextures[1].texDataVersion;

    Init();
    Load();
    decode_fifo(capture_fifo());
    const auto newId = gxState().loadedTextures[0].texObjId;
    ASSERT_NE(newId, oldId);
    ASSERT_EQ(gxState().loadedTextures[0].texDataVersion, oldVersion);
    EnsureTexObjIntervalsLocked();

    ExpectFast(kObject, 1);
    const auto bytes = capture_fifo();
    ASSERT_FALSE(bytes.empty());
    decode_fifo(bytes);
    EXPECT_EQ(gxState().loadedTextures[1].texObjId, newId);
}

TEST_F(RuntimeTextureBindingTest, DirtyAliasesAndAddressReuseUploadBeforeRebinding) {
    Init();
    Warm();
    const auto oldVersion = reinterpret_cast<const GXTexObj_*>(TryGetHostTexObj(kObject))->texDataVersion;
    MarkTexObjsDirtyForRange(0xC0010000, 256);
    EXPECT_TRUE(g_TexObjMeta.at(kObject).needsUpload);
    ExpectFull();
    EXPECT_GT(reinterpret_cast<const GXTexObj_*>(TryGetHostTexObj(kObject))->texDataVersion, oldVersion);
    Warm();
    Memory::Write32(kObject + 0x0C, CanonicalizeGxMainRamAddress(kOtherPixels) >> 5);
    ExpectFull();
    EXPECT_EQ(g_TexObjMeta.at(kObject).dataAddr, CanonicalizeGxMainRamAddress(kOtherPixels));
    auto bytes = capture_fifo();
    decode_fifo(bytes);
    EXPECT_EQ(gxState().loadedTextures[0].data, GuestToHostPtr(kOtherPixels));
}

TEST_F(RuntimeTextureBindingTest, RepeatingASetterCannotHideAGuestImageChange) {
    Init();
    Warm();
    for (bool defer : {false, true}) {
        GxWorker::detail::g_active = defer;
        const auto pixels = defer ? kPixels : kOtherPixels;
        Memory::Write32(kObject + 0x0c, CanonicalizeGxMainRamAddress(pixels) >> 5);
        GX__InitTexObjWrapMode(kObject, GX_REPEAT, GX_CLAMP);
        ExpectFull();
        const auto bytes = capture_fifo();
        ASSERT_FALSE(bytes.empty());
        decode_fifo(bytes);
        EXPECT_EQ(gxState().loadedTextures[0].data, GuestToHostPtr(pixels));
    }
}

TEST_F(RuntimeTextureBindingTest, SetterBeforeFirstLoadPreservesCopiedDescriptor) {
    WriteGuestTexObj(kObject, kPixels, 16, 8, GX_TF_RGB565, GX_REPEAT, GX_CLAMP, false, false, 0);
    GX__InitTexObjWrapMode(kObject, GX_MIRROR, GX_REPEAT);
    ExpectFull();
    decode_fifo(capture_fifo());
    const auto& loaded = gxState().loadedTextures[0];
    EXPECT_EQ(loaded.width(), 16u);
    EXPECT_EQ(loaded.height(), 8u);
    EXPECT_EQ(loaded.format(), GX_TF_RGB565);
    EXPECT_EQ(loaded.data, GuestToHostPtr(kPixels));
}

TEST_F(RuntimeTextureBindingTest, ClearingImageAddressCannotReuseTheOldBinding) {
    Init();
    Warm();
    Memory::Write32(kObject + 0x0c, 0);
    Load();
    const auto bytes = capture_fifo();
    ASSERT_FALSE(bytes.empty());
    decode_fifo(bytes);
    EXPECT_EQ(gxState().loadedTextures[0].width(), 1u);
    EXPECT_EQ(g_boundTexMaps[0].objAddr, 0u);
    EXPECT_FALSE(g_TexObjMeta.at(kObject).validatedLoad.valid);
}

TEST_F(RuntimeTextureBindingTest, PaletteDescriptorIsVisibleBeforeWorkerRuns) {
    GxWorker::detail::g_active = true;
    GX__InitTlutObj(kObject, kPixels, GX_TL_RGB565, 16);
    EXPECT_EQ(Memory::Read32(kObject), GX_TL_RGB565 << 10);
    EXPECT_EQ(Memory::Read32(kObject + 4), 0x64000800u);
    EXPECT_EQ(Memory::Read16(kObject + 8), 16);

    for (uint32_t offset = 0; offset < 12; offset += 4) {
        Memory::Write32(kOtherObject + offset, Memory::Read32(kObject + offset));
    }
    GX__LoadTlut(kOtherObject, 0);
    EXPECT_EQ(Memory::Read32(kOtherObject), (GX_TL_RGB565 << 10) | 0x200u);
    Memory::Write32(kOtherObject + 4, 0x64000880u);
    GxWorker::Sync();
    ASSERT_TRUE(g_TlutObjMeta.contains(kOtherObject));
    EXPECT_EQ(g_TlutObjMeta.at(kOtherObject).dataAddr, CanonicalizeGxMainRamAddress(kPixels));

    Memory::Write32(kOtherObject, GX_TL_RGB5A3 << 10);
    Memory::Write16(kOtherObject + 8, 32);
    GX__LoadTlut(kOtherObject, 0);
    GX__LoadTlut(kOtherObject, 19);
    EXPECT_EQ(Memory::Read32(kOtherObject), (GX_TL_RGB5A3 << 10) | 0x3c0u);
    GxWorker::Sync();
    const auto& meta = g_TlutObjMeta.at(kOtherObject);
    EXPECT_EQ(meta.dataAddr, CanonicalizeGxMainRamAddress(kOtherPixels));
    EXPECT_EQ(meta.entries, 32);
    EXPECT_EQ(meta.format, GX_TL_RGB5A3);
}

TEST_F(RuntimeTextureBindingTest, PaletteRegionTracksDescriptorAndIndexedMapBeforeWorkerRuns) {
    constexpr uint32_t small = kGuestGxData + 0x4c8;
    constexpr uint32_t large = kGuestGxData + 0x508;
    GxWorker::detail::g_active = true;
    Memory::Write16(kObject + 10, 0x1234);
    GX__InitTlutObj(kObject, kPixels, GX_TL_RGB565, 16);
    GX__LoadTlut(kObject, 15);
    GX__LoadTlut(kObject, 19);
    EXPECT_EQ(Memory::Read32(small), 0x650042f0u);
    EXPECT_EQ(Memory::Read32(small + 4), (GX_TL_RGB565 << 10) | 0x2f0u);
    EXPECT_EQ(Memory::Read32(large), 0x650103c0u);
    EXPECT_EQ(Memory::Read32(large + 4), (GX_TL_RGB565 << 10) | 0x3c0u);
    EXPECT_EQ(Memory::Read32(large + 8), 0x64000800u);
    EXPECT_EQ(Memory::Read32(large + 12), 0x00101234u);

    GX__InitTexObjCI(kOtherObject, kOtherPixels, 8, 8, GX_TF_C8, GX_REPEAT, GX_CLAMP, 0, 19);
    Load(kOtherObject, 7);
    EXPECT_EQ(Memory::Read32(large + 4), 0xbb0003c0u | (GX_TL_RGB565 << 10));
    EXPECT_EQ(Memory::Read32(small + 4), (GX_TL_RGB565 << 10) | 0x2f0u);
    Memory::Write32(kGuestGxData + 0x51c, 0x80004000);
    GX__LoadTlut(kObject, 19);
    Load(kOtherObject, 0);
    EXPECT_EQ(Memory::Read32(large + 4), 0xbb0003c0u | (GX_TL_RGB565 << 10));
    GxWorker::Sync();
}

TEST_F(RuntimeTextureBindingTest, InvalidPaletteRewriteDoesNotLoadStaleData) {
    GX__InitTlutObj(kObject, kPixels, GX_TL_RGB565, 16);
    GX__LoadTlut(kObject, 0);
    ASSERT_FALSE(capture_fifo().empty());
    Memory::Write16(kObject + 8, 0);
    GX__LoadTlut(kObject, 0);
    EXPECT_TRUE(capture_fifo().empty());
    Memory::Write16(kObject + 8, 16);
    Memory::Write32(kObject + 4, 0x64020000u);
    GX__LoadTlut(kObject, 0);
    EXPECT_TRUE(capture_fifo().empty());
}

TEST_F(RuntimeTextureBindingTest, RecordedPaletteRestoresAddressSizeAndFormat) {
    AuroraGXSetTextureResolver([](uint32_t address, uint32_t size) -> const void* {
        return GuestToHostPtr(address, size);
    });
    GX__InitTlutObj(kObject, kPixels, GX_TL_RGB565, 256);
    recordedBytes.clear();
    g_dlRecordState.active = true;
    AuroraGXBeginRegisterList(WriteDisplayListData);
    GX__LoadTlut(kObject, 0);
    AuroraGXRecordTexture(0, 0, 0, 0, 0, Memory::Read32(kObject));
    AuroraGXEndRegisterList(GX_TRUE);
    g_dlRecordState.active = false;
    EXPECT_TRUE(capture_fifo().empty());

    GX__InitTlutObj(kOtherObject, kOtherPixels, GX_TL_IA8, 16);
    GX__LoadTlut(kOtherObject, 0);
    const auto live = capture_fifo();
    for (int i = 0; i < 2; ++i) {
        decode_fifo(live);
        const auto& palette = gxState().loadedTluts[0];
        EXPECT_EQ(palette.numEntries, 16);
        EXPECT_EQ(palette.format, GX_TL_IA8);
        decode_fifo(recordedBytes);
        EXPECT_EQ(palette.data, GuestToHostPtr(kPixels, 512));
        EXPECT_EQ(palette.numEntries, 256);
        EXPECT_EQ(palette.format, GX_TL_RGB565);
    }
    AuroraGXSetTextureResolver(nullptr);
}

TEST_F(RuntimeTextureBindingTest, PaletteFormatsAlwaysKeepFullPathAcrossTlutChanges) {
    for (uint32_t format : {GX_TF_C4, GX_TF_C8, GX_TF_C14X2}) {
        Init(kObject, kPixels, format);
        Warm();
        ExpectFull();
        GX__InitTlutObj(kOtherObject, kOtherPixels, GX_TL_RGB565, 16);
        GX__LoadTlut(kOtherObject, 0);
        MarkTlutObjsDirtyForRange(kOtherPixels, 32);
        GX__LoadTlut(kOtherObject, 0);
        ExpectFull();
    }
}

TEST_F(RuntimeTextureBindingTest, InvalidationAndCopyEvictionPreserveMetadataValidation) {
    Init();
    Load();
    EnsureTexObjIntervalsLocked();
    auto bind = capture_fifo();
    ASSERT_FALSE(bind.empty());
    decode_fifo(bind);
    ASSERT_EQ(gxState().loadedTextures[0].data, GuestToHostPtr(kPixels));
    GX__InvalidateTexAll();
    auto invalidate = capture_fifo();
    ASSERT_FALSE(invalidate.empty());
    decode_fifo(invalidate);
    ExpectFast();
    EXPECT_TRUE(capture_fifo().empty());
    void* copyDest = GuestToHostPtr(kPixels);
    ASSERT_NE(copyDest, nullptr);
    gxState().copyTextures[copyDest] = {.revision = 1};
    GXDestroyCopyTex(copyDest);
    decode_fifo(capture_fifo());
    EXPECT_FALSE(gxState().copyTextures.contains(copyDest));
    ExpectFast();
    EXPECT_TRUE(capture_fifo().empty());
}

TEST_F(RuntimeTextureBindingTest, ResetAndHostDestructionCannotReuseCompletedLoad) {
    Init();
    Warm();
    InvalidateTexObjLoads();
    ExpectFull();
    EXPECT_FALSE(capture_fifo().empty());
    Warm();
    g_TexObjMeta.at(kObject).host->Destroy();
    ExpectFull();
    EXPECT_TRUE(g_TexObjMeta.at(kObject).host->constructed);
}

TEST_F(RuntimeTextureBindingTest, UnreadableSnapshotDoesNotBecomeValidated) {
    Init();
    Warm();
    TextureBindingTest::unreadableObject = CanonicalizeGxMainRamAddress(kObject);
    ExpectFull();
    EXPECT_FALSE(g_TexObjMeta.at(kObject).validatedLoad.valid);
    TextureBindingTest::unreadableObject = 0;
    ExpectFull();
    EXPECT_TRUE(g_TexObjMeta.at(kObject).validatedLoad.valid);
}

TEST_F(RuntimeTextureBindingTest, NullDescriptorDoesNotStampRegistersOverBootMemory) {
    Memory::Write32(0x80000000, 0x41424344);
    const auto boot = CaptureTexObjBytes(0x80000000);
    Load(0, 7);
    GxWorker::Sync();
    EXPECT_EQ(CaptureTexObjBytes(0x80000000), boot);
}

TEST_F(RuntimeTextureBindingTest, InvalidMapDoesNotCaptureOrValidateDescriptor) {
    Init();
    for (bool defer : {false, true}) {
        SCOPED_TRACE(defer);
        GxWorker::detail::g_active = defer;
        auto& validation = g_TexObjMeta.at(kObject).validatedLoad;
        validation.Invalidate();
        Load(kObject, 8);
        GxWorker::Sync();
        EXPECT_FALSE(validation.valid);
        EXPECT_TRUE(capture_fifo().empty());

        TextureBindingTest::unreadableObject = CanonicalizeGxMainRamAddress(kObject);
        const auto accesses = TextureBindingTest::unreadableObjectAccesses;
        Memory::Write32(kGuestGxData + 0x5FC, 0x20);
        Memory::Write16(kGuestGxData + 2, 0x1234);

        Load(kObject, 8);
        EXPECT_EQ(Memory::Read32(kGuestGxData + 0x5FC), 0x21u);
        EXPECT_EQ(Memory::Read16(kGuestGxData + 2), 0u);
        GxWorker::Sync();
        EXPECT_EQ(TextureBindingTest::unreadableObjectAccesses, accesses);
        EXPECT_FALSE(validation.valid);
        EXPECT_TRUE(capture_fifo().empty());

        TextureBindingTest::unreadableObject = 0;
        ExpectFull();
        EXPECT_TRUE(validation.valid);
        capture_fifo();
    }
}

TEST_F(RuntimeTextureBindingTest, InvalidGuestDescriptorKeepsPlaceholderFallback) {
    Init();
    Load();
    EnsureTexObjIntervalsLocked();
    decode_fifo(capture_fifo());
    auto& loaded = gxState().loadedTextures[0];
    ASSERT_EQ(loaded.data, GuestToHostPtr(kPixels));
    const auto validId = loaded.texObjId;

    WriteGuestTexObj(kOtherObject, kOtherPixels, 8, 8, GX_CTF_R4, GX_CLAMP, GX_CLAMP, false, false, 0);
    Load(kOtherObject);
    auto bytes = capture_fifo();
    ASSERT_FALSE(bytes.empty());
    decode_fifo(bytes);
    EXPECT_EQ(loaded.width(), 1u);
    EXPECT_EQ(loaded.height(), 1u);
    EXPECT_NE(loaded.texObjId, validId);
    EXPECT_EQ(g_boundTexMaps[0].objAddr, 0u);

    EnsureTexObjIntervalsLocked();
    ExpectFast();
    bytes = capture_fifo();
    ASSERT_FALSE(bytes.empty());
    decode_fifo(bytes);
    EXPECT_EQ(loaded.texObjId, validId);
    EXPECT_EQ(loaded.data, GuestToHostPtr(kPixels));
}

TEST_F(RuntimeTextureBindingTest, DISABLED_BenchmarkRepeatedLoads) {
    Init();
    Warm();
    constexpr uint32_t iterations = 250000;
    auto& validation = g_TexObjMeta.at(kObject).validatedLoad;
    for (bool forceFull : {true, false}) {
        const auto checks = TextureBindingTest::rangeChecks;
        const auto begin = std::chrono::steady_clock::now();
        for (uint32_t i = 0; i < iterations; ++i) {
            if (forceFull) validation.Invalidate();
            Load();
        }
        const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - begin).count();
        std::printf("texture-load full=%d iterations=%u ns=%lld range-checks=%llu\n", forceFull, iterations,
                    static_cast<long long>(elapsed),
                    static_cast<unsigned long long>(TextureBindingTest::rangeChecks - checks));
    }
}
} // namespace
