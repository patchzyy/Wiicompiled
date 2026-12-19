#include "controller_speakers.h"

#include "abi_bridge.h"
#include "guest_function_imports.h"
#include "memory.h"

namespace ControllerSpeakers {

// Scale PCM before the game's stateful ADPCM encoder, including Home Menu sounds.
extern "C" void EncodeSpeakerAudio(CpuContext* ctx) {
    const float gain = Gain(WiiRemote);
    const uint32_t pcm = ctx->gpr[5];
    const uint32_t count = ctx->gpr[6];
    std::array<int16_t, 40> original;
    if (gain >= 1.0f || count > original.size()) {
        MKW_GUEST_NEXT(801BD1C0)(ctx);
        return;
    }
    for (uint32_t i = 0; i < count; ++i) {
        original[i] = static_cast<int16_t>(Memory::Read16(pcm + i * 2));
        Memory::Write16(pcm + i * 2, static_cast<int16_t>(original[i] * gain));
    }
    MKW_GUEST_NEXT(801BD1C0)(ctx);
    for (uint32_t i = 0; i < count; ++i) Memory::Write16(pcm + i * 2, original[i]);
}
REGISTER_NATIVE_WRAPPER_AS(0x801BD1C0, EncodeSpeakerAudio, "EncodeSpeakerAudio");

// RSARPlayer's race selector only considers wheel and nunchuk controllers.
// Use the kart's race controller to resolve the physical PAD port.
extern "C" void RaceSpeakerLine(CpuContext* ctx) {
    const uint32_t kart = ctx->gpr[3];
    MKW_GUEST_NEXT(80713BC4)(ctx);
    if (ctx->gpr[3] || !ActiveLines()) return;

    ctx->gpr[3] = kart;
    MKW_GUEST_FUNC(805903F4)(ctx); // Kart::Link::GetControllerHolder
    const uint32_t controller = Memory::Read32(ctx->gpr[3] + 4);
    ctx->gpr[3] = 0;
    if (controller && Memory::Read32(Memory::Read32(controller) + 0x34) == MKW_GADDR(80522864)) {
        ctx->gpr[3] = OutputLine(Memory::Read32(controller + 0x9c));
    }
}
REGISTER_NATIVE_WRAPPER_AS(0x80713BC4, RaceSpeakerLine, "RaceSpeakerLine");

// PlaySound resolves menu controller IDs internally. Only extend the main-only
// output of its player-specific handle when the game asks to route that sound.
thread_local uint32_t menuPlayer = UINT32_MAX;

extern "C" void PlayMenuSound(CpuContext* ctx) {
    const uint32_t previous = menuPlayer;
    menuPlayer = ctx->gpr[5];
    MKW_GUEST_NEXT(8071497C)(ctx);
    menuPlayer = previous;
}
REGISTER_NATIVE_WRAPPER_AS(0x8071497C, PlayMenuSound, "PlayMenuSound");

extern "C" void SetSpeakerLines(CpuContext* ctx) {
    if (ctx->gpr[4] == 1 && menuPlayer < 4 && ActiveLines() && ctx->gpr[3] == MKW_GADDR(809C282C)) {
        const uint32_t section = Memory::Read32(MKW_GADDR(809C1E38));
        const uint32_t id = Memory::Read32(section + 0x34 + menuPlayer * 0x10 + 8);
        if ((id & 0xff) == 0x24) ctx->gpr[4] |= OutputLine((id >> 8) - 1);
    }
    const uint32_t handle = ctx->gpr[3];
    const uint32_t lines = ctx->gpr[4];
    const uint32_t sony = lines & ActiveLines();
    MKW_GUEST_NEXT(80713C80)(ctx);
    if (!handle) return;

    const uint32_t sound = Memory::Read32(handle);
    if (!sound) return;
    if (!sony) {
        // At zero WPAD volume the game can leave BasicSound::mOutputLineFlag unchanged.
        SetSoundLines(sound, Memory::Read32(sound + 0xb8));
        return;
    }

    // Give only the Sony lines unity gain here. Their USB streams apply F10.
    SetSoundLines(sound, lines);
    ctx->gpr[3] = sound;
    ctx->gpr[4] = lines;
    MKW_GUEST_FUNC(8008F640)(ctx); // BasicSound::SetOutputLine
    for (unsigned channel = 0; channel < 4; ++channel) {
        if (!(sony & (2u << channel))) continue;
        ctx->gpr[3] = sound;
        ctx->gpr[4] = channel;
        ctx->fpr[1].d = 1.0;
        MKW_GUEST_FUNC(8008F650)(ctx); // BasicSound::SetRemoteOutVolume
    }
}
REGISTER_NATIVE_WRAPPER_AS(0x80713C80, SetSpeakerLines, "SetSpeakerLines");

extern "C" void ShutdownSpeakerSound(CpuContext* ctx) {
    const uint32_t sound = ctx->gpr[3];
    MKW_GUEST_NEXT(8008F2C0)(ctx);
    SetSoundLines(sound, 0);
}
REGISTER_NATIVE_WRAPPER_AS(0x8008F2C0, ShutdownSpeakerSound, "ShutdownSpeakerSound");

} // namespace ControllerSpeakers
