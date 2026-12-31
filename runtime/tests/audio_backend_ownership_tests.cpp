#include "audio_backend.h"
#include "controller_speakers.h"
#include "audio_dma_clock.h"
#include "hle/audio/ai_dma.h"
#include <SDL3/SDL_init.h>

#include <iostream>
#include <stdexcept>
#include <vector>

struct SDL_AudioStream { int id; };

namespace {
int references = 1;
int initCalls = 0;
int quitCalls = 0;
int streams = 0;
int opens = 0;
bool failInit = false;
bool failOpen = false;
bool failFormat = false;
bool failResume = false;
bool failGain = false;
float gain = 1.0f;
float speed = 1.0f;
int queuedBytes = 0;
int availableBytes = 0;
int inputRate = 0;
int pushed = 0;
int pushedBytes = 0;

void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
}

extern "C" const char* SDL_GetError() { return "injected failure"; }
extern "C" bool SDL_InitSubSystem(uint32_t flags) {
    Require(flags == SDL_INIT_AUDIO, "unexpected subsystem");
    ++initCalls;
    if (failInit) return false;
    ++references;
    return true;
}
extern "C" void SDL_QuitSubSystem(uint32_t) { --references; ++quitCalls; }
extern "C" SDL_AudioStream* SDL_OpenAudioDeviceStream(
    SDL_AudioDeviceID, const SDL_AudioSpec* spec, SDL_AudioStreamCallback, void*) {
    ++opens;
    Require(references == 2 && spec->channels == 2, "stream must own an audio reference");
    if (failOpen) return nullptr;
    inputRate = spec->freq;
    ++streams;
    return new SDL_AudioStream{opens};
}
extern "C" void SDL_DestroyAudioStream(SDL_AudioStream* stream) {
    Require(stream && streams == 1, "stream destroyed twice");
    queuedBytes = availableBytes = 0;
    --streams;
    delete stream;
}
extern "C" bool SDL_ResumeAudioStreamDevice(SDL_AudioStream*) { return !failResume; }
extern "C" bool SDL_SetAudioStreamGain(SDL_AudioStream*, float value) {
    gain = value;
    return !failGain;
}
extern "C" bool SDL_SetAudioStreamFrequencyRatio(SDL_AudioStream*, float ratio) {
    speed = ratio;
    return true;
}
extern "C" bool SDL_SetAudioStreamFormat(SDL_AudioStream*, const SDL_AudioSpec* input, const SDL_AudioSpec* output) {
    Require(input && input->format == SDL_AUDIO_S16LE && input->channels == 2 && !output, "changed playback format");
    if (failFormat) return false;
    inputRate = input->freq;
    return true;
}
extern "C" bool SDL_GetAudioStreamFormat(SDL_AudioStream*, SDL_AudioSpec*, SDL_AudioSpec* output) {
    *output = {SDL_AUDIO_F32LE, 2, 48000};
    return true;
}
extern "C" int SDL_GetAudioStreamAvailable(SDL_AudioStream*) { return availableBytes; }
extern "C" int SDL_GetAudioStreamQueued(SDL_AudioStream*) { return queuedBytes; }
extern "C" bool SDL_PutAudioStreamData(SDL_AudioStream*, const void*, int bytes) {
    ++pushed;
    pushedBytes += bytes;
    return true;
}

// plays 32 khz blocks against a 10 ms device and returns how often the device ran dry.
static int Play(AudioBackend& audio, int blockMs, int burstMs, double deviceRate, int seconds) {
    const std::vector<int16_t> block(blockMs * 64);
    const int blocks = burstMs / blockMs;
    double bytes = 0;
    int dry = 0;
    pushed = pushedBytes = 0;
    for (int ms = 0; ms < seconds * 1000; ++ms) {
        for (int i = 0; ms % burstMs == 0 && i < blocks; ++i) {
            queuedBytes = static_cast<int>(bytes) & ~3;
            availableBytes = 3 * queuedBytes; // 32 khz s16 to 48 khz f32
            const int before = pushedBytes;
            Require(audio.PushSamplesLE16(block.data(), block.size()), "failed to submit audio");
            Require(pushedBytes > before, "steady playback dropped a block");
            Require(speed >= 0.997f && speed <= 1.003f, "excessive clock correction");
            bytes += pushedBytes - before;
        }
        if (ms % 10 != 9) continue;
        bytes -= 1280 * deviceRate * speed;
        if (bytes < 0) {
            bytes = 0;
            ++dry;
        }
    }
    queuedBytes = availableBytes = 0;
    return dry;
}

static void TestOutputDrift(AudioBackend& audio) {
    for (const double rate : {0.999, 1.0, 1.001}) {
        for (const int burst : {3, 21}) {
            Require(Play(audio, 3, burst, rate, 180) == 0, "bursts or device drift ran the output dry");
        }
        Require(Play(audio, 20, 20, rate, 180) == 0, "long blocks ran the output dry");
    }
    Require(Play(audio, 60, 60, 1.0, 60) == 0, "the cushion left no room for a long block");
    queuedBytes = 6400; // 50 ms
    availableBytes = 3 * queuedBytes;
    int16_t block[192]{};
    for (int i = 0; i < 100; ++i) audio.PushSamplesLE16(block, 192);
    Require(speed == 1.0f, "normal playback stayed corrected");
    queuedBytes = availableBytes = 0;
}

static void TestLongTransfer(AudioBackend& audio) {
    uint8_t block[16000]{}; // 125 ms of stereo at 32 khz
    const int before = pushed;
    queuedBytes = 0;
    Require(audio.PushWiiAiSamplesBE16(block, sizeof(block)) && pushed == before + 1,
            "an empty queue dropped a long dma transfer");
    queuedBytes = sizeof(block);
    availableBytes = -1;
    Require(audio.PushWiiAiSamplesBE16(block, 32) && pushed == before + 1,
            "audio accumulated behind a long dma transfer");
    queuedBytes = 4;
    availableBytes = 8;
    Require(audio.PushWiiAiSamplesBE16(block, sizeof(block)) && pushed == before + 1,
            "a long dma transfer bypassed backpressure");
    availableBytes = 0;
    Require(audio.PushWiiAiSamplesBE16(block, sizeof(block)) && pushed == before + 2,
            "resampler padding blocked the next transfer");
}

static void TestRateSwitch(AudioBackend& audio) {
    const int opened = opens;
    const int before = pushed;
    uint8_t block[3840]{};
    queuedBytes = 14080; // 110 ms at 32 khz
    availableBytes = 42240;
    Require(audio.Init(48000, 2) && inputRate == 48000 && opens == opened && queuedBytes == 14080,
            "rate increase discarded the queued stream");
    Require(audio.PushWiiAiSamplesBE16(block, sizeof(block)) && pushed == before,
            "rate increase admitted more than 120 ms");
    queuedBytes = 19200; // 100 ms at 48 khz
    availableBytes = 38400;
    Require(audio.Init(32000, 2) && inputRate == 32000 && opens == opened && queuedBytes == 19200,
            "rate decrease discarded the queued stream");
    Require(audio.PushWiiAiSamplesBE16(block, 2560) && pushed == before + 1,
            "rate decrease dropped a block that fit");
    queuedBytes = availableBytes = 0;
}

static void TestDmaRegisters() {
    AIDma dma;
    dma.Configure(0xd012345fu, 0x10019fu);
    Require(dma.programmed.startAddr == 0x10123440u && dma.programmed.length == 384, "dma ignored register masks");
    Require(!dma.Poll(3000, false, false) && dma.BytesLeft() == 0, "dma advanced before enable");
    dma.Start();
    Require(dma.BytesLeft() == 352, "initial burst count was not zero-based");
    Require(!dma.Poll(0, false, false), "dma interrupted synchronously at enable");
    const auto initial = dma.Poll(249, false, false);
    Require(initial && initial->length == 0 && dma.BytesLeft() == 352, "initial interrupt consumed samples");
    Require(!dma.Poll(1, false, false) && dma.BytesLeft() == 320, "first burst did not complete");
    Require(!dma.Poll(2500, false, false) && dma.BytesLeft() == 0, "last burst never reached zero");
    Require(dma.Poll(250, false, false) && dma.BytesLeft() == 352, "dma failed to reload");
    Require(!dma.Poll(1500, false, false), "dma completed early");
    dma.Stop();
    Require(!dma.enabled && !dma.Poll(5000, false, false), "disabled dma kept running");
    dma.SetRate(AIDma::HighRate);
    Require(dma.BytesLeft() == 160, "stopping dma cleared the remaining burst count");
    dma.Start();
    Require(dma.BytesLeft() == 352, "restarting dma did not reload the transfer");
    Require(dma.Poll(1000, false, false) && dma.BytesLeft() == 160, "restart retained stale progress");
    Require(dma.Poll(1000, false, false).has_value(), "48 kHz dma used the wrong period");
    Require(!dma.Poll(1000, false, false), "dma completed before rate switch");
    dma.SetRate(AIDma::DefaultRate);
    Require(dma.BytesLeft() == 160, "rate switch changed the number of frames in flight");
    Require(dma.Poll(1500, false, false).has_value(), "48 to 32 kHz switch lost dma progress");
    Require(!dma.Poll(1500, false, false), "dma completed before reverse rate switch");
    dma.SetRate(AIDma::HighRate);
    Require(dma.BytesLeft() == 160 && dma.Poll(1000, false, false), "32 to 48 kHz switch lost dma progress");
    dma.Advance(2000, false, false);
    Require(dma.BytesLeft() == 352, "register poll did not reload silently");
    dma.Configure(0x80002001u, 32);
    Require(dma.Poll(0, false, false) && !dma.Poll(0, false, false), "register poll lost or repeated a callback");
    dma.Start();
    Require(dma.programmed.startAddr == 0x2000 && dma.BytesLeft() == 352, "write replaced the active transfer");
    const auto old = dma.Poll(2000, false, false);
    Require(old && old->startAddr == 0x10123440u && old->length == 384, "dma submitted the wrong buffer");
    Require(dma.BytesLeft() == 0, "single-burst dma count underflowed");
    dma.Configure(0x80002000u, 31);
    const auto last = dma.Poll(2167, false, false);
    Require(last && last->startAddr == 0x2000 && last->length == 32, "short write cancelled the last burst");
    Require(!dma.Poll(3000, false, false) && dma.BytesLeft() == 0, "short dma wrapped to a full block");
    dma.Configure(0x3000, 384);
    Require(!dma.Poll(1999, false, false) && dma.Poll(1, false, false),
            "time without a buffer advanced the next transfer");
}

static void TestPendingDmaRate() {
    AIDma dma;
    dma.Start();
    const auto startup = dma.Poll(1, false, false);
    Require(startup && !startup->length && dma.TakeInterrupt(false), "empty startup lost its load interrupt");
    dma.Configure(0x1000, 384);
    dma.Advance(3000, false, false);
    dma.SetRate(AIDma::HighRate);
    const auto first = dma.Poll(0, false, false);
    const auto second = dma.Poll(2000, false, false);
    Require(first && first->sampleRate == 32000 && second && second->sampleRate == 48000,
            "rate switch retimed a completed dma block");
}

static void TestMaskedDma() {
    AIDmaCallback callback;
    Require(callback.Initialize(0x80003000) == 0x04000000, "ai init unmasked the wrong device");
    callback.address = 0x80004000;
    Require(!callback.Initialize(0) && callback.address == 0x80004000 && callback.stack == 0x80003000,
            "repeated ai init changed the mask or callback");

    AIDma dma;
    dma.Configure(0x1000, 384);
    dma.Start();
    Require(dma.Poll(250, false, false) && !dma.TakeInterrupt(true), "masked startup interrupt escaped");
    dma.Configure(0x2000, 384);
    const auto first = dma.Poll(2750, false, false);
    Require(first && first->startAddr == 0x1000 && !dma.TakeInterrupt(true), "masked dma stopped or interrupted");
    const auto second = dma.Poll(3250, false, false);
    Require(second && second->startAddr == 0x2000 && dma.BytesLeft() == 320 && !dma.TakeInterrupt(true),
            "masked dma failed to reload");
    Require(dma.TakeInterrupt(false) && !dma.TakeInterrupt(false), "unmask lost or duplicated the pending interrupt");
    dma.Poll(2750, false, false);
    dma.Stop();
    Require(!dma.TakeInterrupt(false), "stopped dma kept a pending interrupt");
}

static void TestNestedDmaPoll() {
    AIDma dma;
    dma.Configure(0x1000, 384);
    dma.Start();
    const auto initial = dma.Poll(6000, false, false);
    Require(initial && initial->length == 0, "late startup skipped the initial interrupt");
    Require(!dma.Poll(0, false, true), "nested poll entered the next callback");
    dma.Configure(0x2000, 384);
    const auto first = dma.Poll(0, false, false);
    Require(first && first->startAddr == 0x1000, "reprogramming changed the playing buffer");
    dma.Configure(0x3000, 384);
    const auto second = dma.Poll(0, false, false);
    Require(second && second->startAddr == 0x2000, "nested poll reloaded the previous buffer");
}

static void TestFrameSpacedDma(unsigned blockUs) {
    const double block = blockUs / 1'000'000.0;
    for (unsigned interval : {20'000u, 33'333u, 40'000u}) {
        for (bool mixing : {false, true}) {
            AudioDmaClock clock;
            unsigned blocks = 0;
            for (unsigned frame = 1; frame <= 300; ++frame) {
                // each notification wakes the consumer, which can return to idle immediately.
                if (clock.Poll(interval, block, mixing)) ++blocks;
                while (clock.Poll(0, block, mixing)) ++blocks;
                const unsigned elapsed = frame * interval;
                Require(blocks * blockUs <= elapsed, "dma ran ahead of the guest clock");
                Require(elapsed - blocks * blockUs <= blockUs * (mixing ? 2u : 1u), "frame-spaced dma fell behind");
            }
        }
    }
}

static void TestDmaNotificationBacklog() {
    constexpr double block = 0.003;
    AudioDmaClock clock;
    int queued = 0;
    int consumed = 0;
    for (int poll = 0; poll < 32; ++poll) {
        if (clock.Poll(poll == 0 ? 40'000 : 1'000, block, false)) {
            Require(queued < 4, "dma overflowed the sound thread queue");
            ++queued;
        }
        // the consumer only runs at a safe scheduling point after the poll.
        if (poll % 4 == 3) {
            consumed += queued;
            queued = 0;
        }
    }
    Require(consumed == 23 && clock.Pending() < block, "dma lost the outstanding blocks");
    clock = {};
    Require(!clock.Poll(40'000, block, false, true), "nested poll delivered a dma block");
    Require(clock.Poll(0, block, false) && clock.Pending() > 0.036, "idle poll consumed multiple dma blocks");
    for (int i = 0; i < 12; ++i) Require(clock.Poll(0, block, false), "idle poll lost a queued block");
    Require(!clock.Poll(0, block, false), "idle poll delivered an extra block");
}

static void TestDmaCatchUp() {
    AudioDmaClock clock;
    constexpr double block = 0.003;
    int blocks = 0;
    auto poll = [&](unsigned us) {
        if (clock.Poll(us, block, false)) ++blocks;
    };

    for (int i = 0; i < 300; ++i) poll(1000);
    Require(blocks == 100, "normal playback lost time");
    poll(100000);
    for (int i = 0; i < 50; ++i) poll(0);
    Require((blocks - 100) * 96 < 2048, "successive polls skipped an entire stream half");
    for (int frame = 0; frame < 20; ++frame) {
        const int before = blocks;
        for (int i = 0; i < 33; ++i) poll(1000);
        Require((blocks - before) * 96 < 2048, "catch-up skipped a refill interval");
    }
    Require(blocks == 353, "catch-up lost or duplicated samples");
    clock = {};
    Require(!clock.Poll(3000, block, true), "mix worker should be allowed one block of slack");
    Require(clock.Poll(3000, block, true) && clock.Poll(0, block, false), "deferred mix did not drain");
    clock = {};
    Require(!clock.Poll(100000, 0.125, false), "a long dma transfer completed early");
    Require(clock.Poll(25000, 0.125, false), "a long dma transfer must still finish");
}

int main() {
    try {
        TestDmaRegisters();
        TestPendingDmaRate();
        TestMaskedDma();
        TestNestedDmaPoll();
        for (unsigned blockUs : {3'000u, 60'000u, 125'000u}) TestFrameSpacedDma(blockUs);
        TestDmaNotificationBacklog();
        TestDmaCatchUp();
        auto& audio = AudioBackend::Instance();
        const int16_t samples[] = {1, 2};
        audio.Shutdown();
        Require(references == 1 && quitCalls == 0, "shutdown released somebody else's reference");
        failInit = true;
        Require(!audio.Init(32000, 2), "failed subsystem init accepted");
        audio.Shutdown();
        Require(references == 1 && quitCalls == 0, "failed init acquired ownership");
        failInit = false;
        failOpen = true;
        Require(!audio.Init(32000, 2), "failed open accepted");
        audio.Shutdown();
        Require(references == 1 && quitCalls == 1, "failed open leaked subsystem reference");
        failOpen = false;
        Require(audio.Init(32000, 2), "initial stream failed");
        TestOutputDrift(audio);
        TestLongTransfer(audio);
        TestRateSwitch(audio);
        const int initialized = initCalls;
        const int opened = opens;
        Require(audio.Init(32000, 2) && opens == opened, "same format reopened stream");
        failFormat = true;
        Require(audio.Init(48000, 2) && initCalls == initialized && streams == 1 && opens == opened + 1,
                "failed format change did not reopen the stream");
        failOpen = true;
        Require(!audio.Init(32000, 2) && streams == 0, "failed replacement retained a stream");
        Require(!audio.PushSamplesLE16(samples, 2), "failed replacement stayed ready");
        failOpen = false;
        Require(audio.Init(48000, 2) && streams == 1, "old format falsely reported ready");
        for (int failure = 0; failure < 2; ++failure) {
            failResume = failure == 0;
            failGain = failure == 1;
            Require(!audio.Init(32000, 2) && streams == 0, "failed setup leaked a stream");
            failResume = failGain = false;
            Require(audio.Init(48000, 2) && initCalls == initialized,
                    "retry lost or duplicated subsystem ownership");
        }
        failFormat = false;
        using namespace ControllerSpeakers;
        volume[PS4] = 0.75f;
        audio.SetMasterVolume(0.25f);
        audio.SetMuted(true);
        Require(Gain(PS4) == 0 && Gain(PS5) == 0, "mute left controller audio playing");
        audio.SetMuted(false);
        Require(Gain(PS4) == 0.75f && Gain(PS5) == 1.0f, "master volume or mute changed speaker levels");
        audio.SetSilenced(true);
        Require(gain == 0.0f && audio.Init(32000, 2) && gain == 0.0f,
                "format replacement lost silence");
        audio.SetSilenced(false);
        Require(gain == 0.25f, "silence lost user volume");
        audio.Shutdown();
        audio.Shutdown();
        Require(streams == 0 && references == 1 && quitCalls == 2, "shutdown was unbalanced");
        Require(audio.Init(32000, 2), "shutdown/init failed");
        audio.Shutdown();
        Require(references == 1 && quitCalls == 3, "new lifetime was unbalanced");
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
