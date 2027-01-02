#include "ax_mix_kernels.h"
#include "ax_internal.h"
#include "test_check.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

#if defined(MKW_AX_MIX_REQUIRE_NEON) && !MKW_AX_MIX_NEON
#error The ARM kernel fixture must select NEON
#endif

namespace AxDspHle {
std::atomic<uint8_t*> g_mixMem1{nullptr};
std::atomic<uint8_t*> g_mixMem2{nullptr};
std::atomic<uint32_t> g_aramWindowGeneration{1};
bool ResolveAramWindow(uint32_t, AramWindow&) { return false; }
uint8_t ReadAramByteSlow(uint32_t addr) {
    switch (addr) {
    case 1: return 0x87;
    case 7: return 0x01;
    case 8: return 0x82;
    case 9: return 0x30;
    default: throw std::runtime_error("unexpected accelerator read");
    }
}
}

namespace {

struct Backend {
    const char* name;
    decltype(&AxMixKernels::MixAddRampScalar) mix;
    decltype(&AxMixKernels::ScaleRampScalar) scale;
    decltype(&AxMixKernels::MixAccumRamp32Scalar) accum;
    decltype(&AxMixKernels::StoreBigEndian32Scalar) store;
    decltype(&AxMixKernels::LoadBigEndian32Scalar) load;
};

constexpr Backend kScalar = {"scalar", AxMixKernels::MixAddRampScalar,
    AxMixKernels::ScaleRampScalar, AxMixKernels::MixAccumRamp32Scalar,
    AxMixKernels::StoreBigEndian32Scalar, AxMixKernels::LoadBigEndian32Scalar};
#if MKW_AX_MIX_NEON
constexpr const char* kSelectedName = "NEON";
#elif MKW_AX_MIX_AVX2
constexpr const char* kSelectedName = "AVX2";
#else
constexpr const char* kSelectedName = "selected scalar";
#endif
constexpr Backend kSelected = {kSelectedName, AxMixKernels::MixAddRamp,
    AxMixKernels::ScaleRamp, AxMixKernels::MixAccumRamp32,
    AxMixKernels::StoreBigEndian32, AxMixKernels::LoadBigEndian32};

uint32_t g_random = 0x12345678u;

char g_case[192]{};

// says which randomized case failed.
void RequireCase(bool condition, const char* message, int line = __builtin_LINE()) {
    if (!condition) Require(false, std::string(g_case) + ": " + message, __FILE__, line);
}

uint32_t NextRandom() {
    g_random ^= g_random << 13;
    g_random ^= g_random >> 17;
    g_random ^= g_random << 5;
    return g_random;
}

void TestMonoMix() {
    int32_t left = 10;
    int32_t right = -20;
    AxMixKernels::MixMonoToLR(left, right, 30, true);
    Require(left == -20 && right == 10, "surround signal lost its opposite polarity");
    AxMixKernels::MixMonoToLR(left, right, 0xfffffff6u, false);
    Require(left == -30 && right == 0, "mono signal changed polarity");
    AxMixKernels::MixMonoToLR(left, right, 0x80000000u, true);
    Require(left == 0x7fffffe2 && right == INT32_MIN, "surround accumulator did not wrap");
}

void TestAuxLRSC() {
    const uint16_t ramp[] = {0x8000, 0x4000, 0};
    int32_t auxLeft[] = {1, 2, 3};
    int32_t buses[4][3] = {{10, -1, 7}};
    const int32_t returns[4][3] = {{8, 6, 4}, {7, 4, 3}, {6, 2, 2}, {5, -3, 1}};
    AxMixKernels::MixAuxLRSC(auxLeft, {buses[0], buses[1], buses[2], buses[3]}, ramp, 3,
        [&](size_t channel, int32_t* dst, uint32_t count) {
            std::copy_n(returns[channel], count, dst);
        });
    const int32_t expected[4][3] = {{18, 2, 7}, {7, 2, 0}, {6, 1, 0}, {5, -2, 0}};
    for (size_t i = 0; i < 4; ++i) {
        Require(std::equal(std::begin(buses[i]), std::end(buses[i]), expected[i]), "wrong lrsc return mix");
    }
    Require(std::equal(std::begin(auxLeft), std::end(auxLeft), returns[3]),
            "lrsc lost the unscaled center return on the left aux bus");
}

void TestAuxCapacity() {
    AxMixKernels::AuxInputList inputs;
    for (uint32_t i = 0; i < inputs.kCapacity; ++i) {
        inputs.Add(0x1000);
    }
    Require(inputs.canDefer && inputs.count == inputs.kCapacity, "full aux list rejected");
    const auto full = inputs.addresses;
    inputs.Add(0x4000);
    inputs.Add(0x5000);
    Require(!inputs.canDefer && inputs.count == inputs.kCapacity && inputs.addresses == full,
            "oversized aux list allowed an incomplete snapshot");
}

void TestAuxOverlap() {
    using Block = std::array<int32_t, AxDspHle::kAxSamplesPerFrame>;
    Block input{}, left{}, right{};
    left.fill(11);
    right.fill(22);
    constexpr uint32_t base = 0x00100000;
    constexpr uint32_t bytes = AxDspHle::kAxSamplesPerFrame * sizeof(int32_t);
    AxMixKernels::OverlayAuxWrite(base + 4, input, base, left);
    AxMixKernels::OverlayAuxWrite(base + 4, input, base + bytes, right);
    Block expected = left;
    expected.back() = 22;
    Require(input == expected, "aux read missed an adjacent channel");
    AxMixKernels::OverlayAuxWrite(base + 4, input, base + 4 + bytes, right);
    AxMixKernels::OverlayAuxWrite(base + 4, input, 0x90100004, right);
    Require(input == expected, "unrelated aux upload changed the snapshot");
    AxMixKernels::OverlayAuxWrite(0x80100004, input, 0xc0100004, right);
    Require(input == right, "aux read missed a later upload through an alias");
    AxMixKernels::OverlayAuxWrite(0x10100004, input, 0x90100004, left);
    Require(input == left, "aux read missed a mem2 upload through an alias");

    std::array<int32_t, 2> partial = {0x11223344, 0x55667700};
    const std::array<int32_t, 2> data = {0x01020304, 0x05060708};
    AxMixKernels::OverlayAuxWrite(base, partial, base + 1, data);
    Require(partial == std::array<int32_t, 2>{0x11010203, 0x04050607}, "wrong aux byte order");
    AxMixKernels::OverlayAuxWrite(base + 1, partial, base, data);
    Require(partial == std::array<int32_t, 2>{0x02030405, 0x06070807}, "wrong aux read offset");
}

void TestAdpcmSaturation() {
    AxDspHle::AXPBWii pb{};
    pb.running = 1;
    pb.audio_addr.cur_addr_lo = 2;
    pb.audio_addr.end_addr_lo = 3;
    pb.adpcm.pred_scale = 13;
    AxDspHle::Accelerator accel;
    accel.Setup(&pb);
    Require(accel.ReadSample() == -32768, "negative adpcm saturation lost one bit");
    Require(accel.ReadSample() == 32767, "positive adpcm saturation failed");
    Require(pb.adpcm.yn2 == -32768 && pb.adpcm.yn1 == 32767, "adpcm history lost clipped samples");
    Require(!pb.running && accel.ReadSample() == 0, "voice read past the inclusive end");
}

void TestAdpcmHeader() {
    AxDspHle::AXPBWii pb{};
    pb.running = 1;
    pb.audio_addr.cur_addr_hi = 0x4000;
    pb.audio_addr.cur_addr_lo = 15;
    pb.audio_addr.end_addr_lo = 31;
    pb.adpcm.pred_scale = 0xff80;
    AxDspHle::Accelerator accel;
    accel.Setup(&pb);
    Require(pb.audio_addr.cur_addr_hi == 0 && pb.adpcm.pred_scale == 0,
            "unmasked accelerator state with no input consumed");
    Require(accel.ReadSample() == 1 && pb.audio_addr.cur_addr_lo == 18 && pb.adpcm.pred_scale == 0x82,
            "adpcm frame transition lost the header byte");
    Require(accel.ReadSample() == 12, "wrong scale after adpcm header");
}

void TestPcmInput() {
    AxDspHle::Accelerator accel;
    for (uint16_t format : {0x15, 0x1d}) {
        AxDspHle::AXPBWii pb{};
        pb.audio_addr.sample_format = format;
        pb.audio_addr.cur_addr_lo = 5;
        pb.audio_addr.end_addr_lo = 10;
        pb.adpcm.gain = 1;
        pb.adpcm.coefs[0] = 2;
        pb.adpcm.yn1 = -3;
        accel.Setup(&pb);
        Require(accel.ReadSample() == -6 && pb.adpcm.yn2 == -3, "mmio pcm lost its history");
        Require(pb.audio_addr.cur_addr_lo == (format == 0x15 ? 5 : 6), "wrong mmio pcm advance");
    }

    AxDspHle::AXPBWii pb{};
    pb.audio_addr.sample_format = 0x39;
    pb.audio_addr.cur_addr_lo = 1;
    pb.audio_addr.end_addr_lo = 2;
    pb.adpcm.gain = 2;
    accel.Setup(&pb);
    Require(accel.ReadSample() == 270, "reserved pcm gain scale should leave the product unshifted");
}

void TestDspMailbox() {
    using namespace AxDspHle;
    DspMailbox box;
    box.Reset(kDspRomReady);
    Require(box.Read() == 0x8071feed && box.Read() == 0x0071feed, "wrong dsp rom handshake");
    box.Reset(kDspInit);
    Require(TaskCallbackForMail(box.Read(), 1) == DspCallback::Init && box.pending.empty(),
            "task init left a stale mailbox word");
    for (int i = 0; i < 1000; ++i) {
        box.pending.push_back(kDspSync);
        box.pending.push_back(kDspYield);
        Require(TaskCallbackForMail(box.Read(), 1) == DspCallback::Request &&
                TaskCallbackForMail(box.Read(), 1) == DspCallback::Resume && box.pending.empty(),
                "dsp task lost a callback or accumulated mail");
    }
    Require(TaskCallbackForMail(box.Read(), 1) == DspCallback::None, "empty mailbox repeated a callback");
    Require(TaskCallbackForMail(kDspYield, 3) == DspCallback::Done &&
            TaskCallbackForMail(kDspSync, 3) == DspCallback::Request, "task cancellation fired at the wrong mail");
    box.HandleTaskMail(kMailContinue);
    Require(box.pending.empty(), "continue incorrectly acknowledged");
    box.HandleTaskMail(0);
    Require(box.HasTaskMail() && box.Read() == kDspResume, "missing resume without a task prefix");
    box.HandleTaskMail(kMailReset);
    Require(!box.HasTaskMail() && box.Read() == kDspRomReady, "reset did not return to the polled boot rom");
}

void TestVoiceDepop() {
    AxDspHle::AXPBWii pb{};
    pb.dpop.auxC_surround = 12;
    pb.remote_dpop.main0 = -4;
    Require(!AxDspHle::BeginVoiceMix(pb) && pb.dpop.auxC_surround == 12 && pb.remote_dpop.main0 == -4,
            "stopped voice lost its last de-pop samples");
    pb.running = 1;
    Require(AxDspHle::BeginVoiceMix(pb) && pb.dpop.auxC_surround == 0 && pb.remote_dpop.main0 == 0,
            "inactive buses kept stale de-pop samples");
}

void TestVoiceUpdates() {
    using namespace AxDspHle;
    AXPBWii pb{};
    pb.updates.data_lo = 0xfff8;
    pb.updates.num_updates[0] = 1;
    pb.updates.num_updates[2] = 1;
    const std::array<PBUpdate, 2> updates{{{7, 2}, {6, 1}}};
    std::array<uint32_t, 3> controls{};
    size_t ms = 0;
    MixUpdatedVoice(pb, [&](uint32_t addr) {
        return updates.at((addr - 0xfff8u) / sizeof(PBUpdate));
    }, [&](uint32_t control) { controls.at(ms++) = control; });
    Require(controls == std::array<uint32_t, 3>{2, 2, 0x10002}, "stale routing after ax voice update");

    pb.updates.num_updates[1] = 32;
    ms = 0;
    size_t reads = 0;
    MixUpdatedVoice(pb, [&](uint32_t) {
        ++reads;
        return PBUpdate{7, 3};
    }, [&](uint32_t control) { controls.at(ms++) = control; });
    Require(reads == 1 && ms == 3 && controls[2] == 0x10003, "partially applied an oversized ax update list");
}

void TestVoiceTimeDelay() {
    using namespace AxDspHle;
    constexpr uint32_t count = kAxSamplesPerFrame;
    constexpr uint32_t base = 0x00012340;
    std::array<uint16_t, kTimeDelayHistory> memory{};
    auto read = [&](uint32_t addr) { return memory.at((addr - base) / 2); };
    auto write = [&](uint32_t addr, uint16_t value) { memory.at((addr - base) / 2) = value; };

    PBInitialTimeDelay delay{};
    delay.addrMemHigh = base >> 16;
    delay.addrMemLow = base & 0xffff;
    delay.targetLeft = 2;
    delay.offsetRight = 32;
    delay.targetRight = 31;
    std::array<int16_t, kTimeDelayHistory + count> buffer{};
    int16_t* const samples = buffer.data() + kTimeDelayHistory;
    auto next = [&](int first) {
        for (uint32_t i = 0; i < count; ++i) samples[i] = static_cast<int16_t>(first - int(i));
        return DelayVoice(delay, samples, count, read, write);
    };

    VoiceSides sides = next(1000);
    Require(sides.left == samples && sides.right == samples && !memory[0] && !delay.offsetLeft,
            "a voice without a time delay changed");
    delay.on = 1;
    sides = next(1000);
    Require(sides.left[0] == 0 && sides.left[32] == 1000 && sides.right[0] == 1000 && sides.right[95] == 905,
            "wrong first delayed frame");
    Require(delay.offsetLeft == 1 && delay.offsetRight == 31, "a time delay has to move one sample per mix");
    sides = next(904);
    Require(sides.left[0] == 935 && sides.left[31] == 904 && sides.right[0] == 905 && sides.right[1] == 904,
            "a delayed voice lost the end of the previous frame");
    next(-1);
    Require(delay.offsetLeft == 2 && delay.offsetRight == 31, "a time delay moved past its target");
    Require(memory[0] == uint16_t(-65) && memory[31] == uint16_t(-96), "wrong time delay history");
    delay.offsetLeft = 0xffff;
    Require(next(7).left == samples, "a time delay started outside of its history");

    // old ax exchanges a full history each millisecond.
    std::array<uint8_t, kTimeDelayHistory * 2> guest{};
    delay.addrMemHigh = Memory::kMem2PhysicalBase >> 16;
    delay.addrMemLow = 0;
    delay.offsetLeft = delay.targetLeft = 0;
    g_mixMem2.store(guest.data());
    for (uint32_t i = 0; i < kTimeDelayHistory; ++i) {
        BigEndian::Write16(guest.data() + i * 2, static_cast<uint16_t>(0x8000 + i));
        samples[i] = static_cast<int16_t>(0x1234 + i);
    }
    sides = DelayVoice(delay, samples, 32, read, write);
    g_mixMem2.store(nullptr);
    for (uint32_t i = 0; i < kTimeDelayHistory; ++i) {
        Require(sides.left[i] == -32768 + int(i), "wrong delayed sample from mem2");
        Require(BigEndian::Read16(guest.data() + i * 2) == 0x1234 + i, "wrong delay history in mem2");
    }
}

void TestMixerPrograms() {
    using namespace AxDspHle;
    for (uint32_t crc : {0x347112bau, 0x4cc52064u, 0xfa450138u, 0x7699af32u, 0xd9c4bf34u, 0xadbc06bdu}) {
        Require(MixerKnowsUCode(crc), "a wii ax program left the mixer");
    }
    // musyx, gamecube ax, an early wii ax and a program outside of guest memory
    for (uint32_t crc : {0x3389a79eu, 0x07f88145u, 0x5ef56da3u, 0u}) {
        Require(!MixerKnowsUCode(crc), "the mixer took a program with other commands");
    }
}

int32_t Wrap32(int64_t value) {
    const uint32_t bits = static_cast<uint32_t>(value);
    return bits <= 0x7fffffffu ? static_cast<int32_t>(bits)
        : static_cast<int32_t>(static_cast<int64_t>(bits) - 0x100000000ll);
}

int64_t FloorQ15(int64_t product) {
    return product >= 0 ? product / 32768 : -((-product + 32767) / 32768);
}

int16_t ScaleSample(int16_t sample, uint16_t volume) {
    const int64_t scaled = FloorQ15(static_cast<int64_t>(sample) * volume);
    return static_cast<int16_t>(std::clamp<int64_t>(scaled, -32768, 32767));
}

constexpr int16_t kSamples[] = {-32768, 32767, -32767, 16384, -16385, 1, -1, 0};
constexpr int32_t kWords[] = {std::numeric_limits<int32_t>::min(),
    std::numeric_limits<int32_t>::max(), -2147483647, 2147450880,
    -65537, 65537, -1, 0, 1};
constexpr uint16_t kGains[] = {0, 1, 0x3fff, 0x4000, 0x7fff, 0x8000, 0xfffe, 0xffff};

std::vector<uint32_t> Counts() {
    std::vector<uint32_t> counts;
    for (uint32_t count = 0; count <= 40; ++count) counts.push_back(count);
    for (uint32_t count : {63u, 64u, 65u, 95u, 96u, 97u, 159u, 160u, 161u}) {
        counts.push_back(count);
    }
    return counts;
}

void TestRamps(const Backend& backend, uint32_t count, size_t offset,
               uint16_t volume, uint16_t delta, unsigned pattern) {
    std::snprintf(g_case, sizeof(g_case), "%s count=%u offset=%zu volume=%u delta=%u pattern=%u seed=%u",
                  backend.name, count, offset, unsigned(volume), unsigned(delta), pattern, g_random);
    // Source ends at the allocation boundary so ASan also catches tail overreads.
    std::vector<int16_t> input(offset + count, 12345);
    std::vector<int32_t> initial(offset + count + 1, 0x13579bdf);
    for (uint32_t i = 0; i < count; ++i) {
        input[offset + i] = pattern == 0 ? kSamples[i % std::size(kSamples)]
            : static_cast<int16_t>(static_cast<int32_t>(NextRandom() & 0xffffu) - 32768);
        initial[offset + i] = pattern == 0 ? kWords[i % std::size(kWords)]
            : Wrap32(NextRandom());
    }
    const auto original = input;
    auto expectedMix = initial;
    auto expectedScale = input;
    int16_t expectedDpop = -23456;
    uint16_t expectedVolume = volume;
    for (uint32_t i = 0; i < count; ++i) {
        const int16_t scaled = ScaleSample(input[offset + i], expectedVolume);
        expectedMix[offset + i] = Wrap32(static_cast<int64_t>(initial[offset + i]) + scaled);
        expectedScale[offset + i] = scaled;
        expectedDpop = scaled;
        expectedVolume = static_cast<uint16_t>(expectedVolume + delta);
    }
    auto mixed = initial;
    int16_t dpop = -23456;
    RequireCase(backend.mix(mixed.data() + offset, input.data() + offset, count,
                        volume, delta, dpop) == expectedVolume, "mix final volume");
    RequireCase(mixed == expectedMix, "mix output or sentinel");
    RequireCase(dpop == expectedDpop, "mix de-pop sample");
    RequireCase(input == original, "mix modified its source");

    auto scaled = input;
    RequireCase(backend.scale(scaled.data() + offset, count, volume, delta) == expectedVolume,
                "scale final volume");
    RequireCase(scaled == expectedScale, "scale output or prefix");
}

void TestAccum(const Backend& backend, uint32_t count, size_t offset, unsigned pattern) {
    std::snprintf(g_case, sizeof(g_case), "%s count=%u offset=%zu pattern=%u seed=%u",
                  backend.name, count, offset, pattern, g_random);
    std::vector<int32_t> source(offset + count, 0x2468ace);
    std::vector<uint16_t> ramp(offset + count, 12345);
    std::vector<int32_t> initial(offset + count + 1, 0x13579bdf);
    for (uint32_t i = 0; i < count; ++i) {
        source[offset + i] = pattern == 0 ? kWords[i % std::size(kWords)] : Wrap32(NextRandom());
        initial[offset + i] = pattern == 0 ? kWords[(i + 1) % std::size(kWords)]
            : Wrap32(NextRandom());
        ramp[offset + i] = pattern == 0 ? kGains[i % std::size(kGains)]
            : static_cast<uint16_t>(NextRandom());
    }
    const auto originalSource = source;
    const auto originalRamp = ramp;
    auto expected = initial;
    for (uint32_t i = 0; i < count; ++i) {
        expected[offset + i] = Wrap32(static_cast<int64_t>(initial[offset + i]) +
            FloorQ15(static_cast<int64_t>(source[offset + i]) * ramp[offset + i]));
    }
    auto actual = initial;
    backend.accum(actual.data() + offset, source.data() + offset, ramp.data() + offset, count);
    RequireCase(actual == expected, "aux accumulation or sentinel");
    RequireCase(source == originalSource && ramp == originalRamp, "aux modified its source");

    auto aliased = initial;
    expected = initial;
    for (uint32_t i = 0; i < count; ++i) {
        expected[offset + i] = Wrap32(static_cast<int64_t>(initial[offset + i]) +
            FloorQ15(static_cast<int64_t>(initial[offset + i]) * ramp[offset + i]));
    }
    backend.accum(aliased.data() + offset, aliased.data() + offset, ramp.data() + offset, count);
    RequireCase(aliased == expected, "aux in-place accumulation");
}

void TestAccumEdges(const Backend& backend) {
    for (int32_t source : kWords) for (int32_t initial : kWords) for (uint16_t gain : kGains) {
        std::snprintf(g_case, sizeof(g_case), "%s source=%d initial=%d gain=%u",
                      backend.name, source, initial, unsigned(gain));
        std::array<int32_t, 17> src, dst;
        std::array<uint16_t, 17> ramp;
        src.fill(source);
        dst.fill(initial);
        ramp.fill(gain);
        const int32_t expected = Wrap32(static_cast<int64_t>(initial) +
            FloorQ15(static_cast<int64_t>(source) * gain));
        backend.accum(dst.data(), src.data(), ramp.data(), 17);
        RequireCase(std::all_of(dst.begin(), dst.end(), [expected](int32_t v) { return v == expected; }),
                    "aux full-width edge");
    }
}

void TestEndian(const Backend& backend, size_t count, size_t offset) {
    std::snprintf(g_case, sizeof(g_case), "%s count=%zu offset=%zu seed=%u",
                  backend.name, count, offset, g_random);
    std::vector<int32_t> source(offset + count, 0x13579bdf);
    for (size_t i = 0; i < count; ++i) {
        source[offset + i] = i % 2 == 0 ? kWords[(i / 2) % std::size(kWords)] : Wrap32(NextRandom());
    }
    const auto original = source;
    std::vector<uint8_t> expected(offset + count * 4 + 1, 0xa5);
    for (size_t i = 0; i < count; ++i) {
        const uint32_t word = static_cast<uint32_t>(source[offset + i]);
        for (unsigned byte = 0; byte < 4; ++byte) {
            expected[offset + i * 4 + byte] = static_cast<uint8_t>(word >> (24 - byte * 8));
        }
    }
    auto bytes = std::vector<uint8_t>(expected.size(), 0xa5);
    backend.store(bytes.data() + offset, source.data() + offset, count);
    RequireCase(bytes == expected, "big-endian store or sentinel");
    RequireCase(source == original, "store modified its source");

    // Drop the trailing sentinel before loading to expose overreads to ASan.
    std::vector<uint8_t> loadBytes(expected.begin(), expected.end() - 1);
    std::vector<int32_t> loaded(offset + count + 1, 0x13579bdf);
    auto expectedWords = loaded;
    std::copy(source.begin() + offset, source.end(), expectedWords.begin() + offset);
    backend.load(loaded.data() + offset, loadBytes.data() + offset, count);
    RequireCase(loaded == expectedWords, "big-endian load or sentinel");
    RequireCase(std::equal(loadBytes.begin(), loadBytes.end(), expected.begin()), "load modified source");
}

void TestBackend(const Backend& backend) {
    for (uint32_t count : Counts()) for (size_t offset : {1u, 2u, 3u}) {
        for (uint16_t volume : kGains) for (uint16_t delta : kGains) {
            TestRamps(backend, count, offset, volume, delta, 0);
        }
        for (unsigned pattern = 0; pattern < 8; ++pattern) TestAccum(backend, count, offset, pattern);
    }
    for (unsigned trial = 0; trial < 512; ++trial) {
        const size_t count = NextRandom() % 162;
        const size_t offset = 1 + NextRandom() % 3;
        const auto volume = static_cast<uint16_t>(NextRandom());
        const auto delta = static_cast<uint16_t>(NextRandom());
        TestRamps(backend, count, offset, volume, delta, 1);
    }
    TestRamps(backend, 65539, 1, 0xffff, 0xffff, 0);
    TestAccumEdges(backend);
    for (size_t count = 0; count <= 161; ++count) for (size_t offset = 1; offset <= 15; ++offset) {
        TestEndian(backend, count, offset);
    }
}

uint64_t Checksum(uint64_t hash, uint32_t value) {
    return (hash ^ value) * 1099511628211ull;
}

#if defined(_MSC_VER)
#define AX_TEST_NOINLINE __declspec(noinline)
#else
#define AX_TEST_NOINLINE __attribute__((noinline))
#endif

AX_TEST_NOINLINE uint64_t Benchmark(const Backend& backend, const std::string& kernel,
                                   uint32_t count, uint32_t iterations) {
    std::vector<int16_t> samples(count);
    std::vector<int32_t> source(count), bus(count);
    std::vector<uint16_t> ramp(count);
    std::vector<uint8_t> bytes(count * 4 + 1);
    for (uint32_t i = 0; i < count; ++i) {
        samples[i] = kSamples[i % std::size(kSamples)];
        source[i] = kWords[i % std::size(kWords)];
        bus[i] = source[i];
        ramp[i] = kGains[i % std::size(kGains)];
    }
    AxMixKernels::StoreBigEndian32Scalar(bytes.data() + 1, source.data(), count);
    uint16_t volume = 0xfffe;
    int16_t dpop = -12345;
    const auto start = std::chrono::steady_clock::now();
    if (kernel == "mix") {
        for (uint32_t i = 0; i < iterations; ++i) {
            volume = backend.mix(bus.data(), samples.data(), count, volume, 0xffff, dpop);
        }
    } else if (kernel == "scale") {
        for (uint32_t i = 0; i < iterations; ++i) {
            samples[i % count] = kSamples[i % std::size(kSamples)];
            volume = backend.scale(samples.data(), count, volume, 0xffff);
        }
    } else if (kernel == "accum") {
        for (uint32_t i = 0; i < iterations; ++i) {
            backend.accum(bus.data(), source.data(), ramp.data(), count);
        }
    } else if (kernel == "store") {
        for (uint32_t i = 0; i < iterations; ++i) {
            source[i % count] = Wrap32(i);
            backend.store(bytes.data() + 1, source.data(), count);
        }
    } else if (kernel == "load") {
        for (uint32_t i = 0; i < iterations; ++i) {
            bytes[1 + i % (count * 4)] = static_cast<uint8_t>(i);
            backend.load(bus.data(), bytes.data() + 1, count);
        }
    }
    const auto elapsed = std::chrono::duration<double, std::nano>(
        std::chrono::steady_clock::now() - start).count();
    uint64_t hash = Checksum(Checksum(14695981039346656037ull, volume), static_cast<uint16_t>(dpop));
    for (int32_t value : bus) hash = Checksum(hash, static_cast<uint32_t>(value));
    for (int16_t value : samples) hash = Checksum(hash, static_cast<uint16_t>(value));
    for (uint8_t value : bytes) hash = Checksum(hash, value);
    std::printf("%s,%s,%u,%u,%.3f,%.3f,%016llx\n", backend.name, kernel.c_str(), count,
        iterations, elapsed / iterations, elapsed / (static_cast<double>(iterations) * count),
        static_cast<unsigned long long>(hash));
    return hash;
}

void RunBenchmarks(uint32_t iterations) {
    std::puts("backend,kernel,samples,iterations,ns_per_block,ns_per_sample,checksum");
    for (uint32_t count : {6u, 18u, 32u, 96u, 160u}) {
        for (const char* kernel : {"mix", "scale", "accum", "store", "load"}) {
            const uint64_t scalar = Benchmark(kScalar, kernel, count, iterations);
            const uint64_t selected = Benchmark(kSelected, kernel, count, iterations);
            Require(scalar == selected, "benchmark checksum differs");
        }
    }
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc >= 2 && std::string(argv[1]) == "--benchmark") {
            uint32_t iterations = 200000;
            if (argc == 3) {
                const std::string argument = argv[2];
                const auto result = std::from_chars(argument.data(), argument.data() + argument.size(), iterations);
                Require(result.ec == std::errc{} && result.ptr == argument.data() + argument.size() &&
                        iterations > 0 && iterations <= 100000000, "invalid benchmark iterations");
            }
            Require(argc <= 3, "usage: ax_mix_kernels_tests [--benchmark [iterations]]");
            RunBenchmarks(iterations);
        } else {
            Require(argc == 1, "usage: ax_mix_kernels_tests [--benchmark [iterations]]");
            TestMonoMix();
            TestAuxLRSC();
            TestAuxCapacity();
            TestAuxOverlap();
            TestDspMailbox();
            TestVoiceDepop();
            TestVoiceUpdates();
            TestVoiceTimeDelay();
            TestMixerPrograms();
            TestAdpcmSaturation();
            TestAdpcmHeader();
            TestPcmInput();
            g_random = 0x12345678u;
            TestBackend(kScalar);
            g_random = 0x12345678u;
            TestBackend(kSelected);
            std::printf("AX mix kernels (%s): passed\n", kSelected.name);
        }
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
