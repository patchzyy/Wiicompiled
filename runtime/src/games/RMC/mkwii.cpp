#include "mkwii.h"

#include "boot_race.h"
#include "friend_code_keyboard.h"
#include "game_hooks.h"
#include "motion_trick.h"
#include "music_attenuation.h"
#include "runtime_product.h"

uint32_t ModelOfMatrices(uint32_t address);

namespace {

[[maybe_unused]] const bool g_mkwiiHooksInstalled = [] {
    g_gameHooks = {
        .title = "Mario Kart Wii",
        .logName = RuntimeProduct::IsRetroRewind() ? "retro_rewind" : "base",
        .windowTitle = RuntimeProduct::Active().displayName,
        .keyboardDefaults = "Default: WASD to steer, mouse left to accelerate, Space to brake.",
        .options = "--race[=<course id>] or --race-cpu",
        .parseOption = BootRace::ParseArgument,
        .startsUnattended = BootRace::Requested,
        .fitCanvas = Mkwii::FitCanvas,
        .beforeOffscreenDraw = Mkwii::KeepOffscreenScale,
        .paneHandover = true,
        .modelOfMatrices = ModelOfMatrices,
        .handleEvents = FriendCodeKeyboard::HandleEvents,
        .adjustPads = MotionTrick::Apply,
        .tickAudio = MusicAttenuation::TickGuest,
        .endsStartupScreen = true,
        .applySettings = Mkwii::ApplySettings,
        .drawControllerSettings = Mkwii::DrawControllerSettings,
        .drawVolumeSettings = Mkwii::DrawVolumeSettings,
        .drawAudioSettings = Mkwii::DrawAudioSettings,
        .drawGraphicsSettings = Mkwii::DrawGraphicsSettings,
    };
    return true;
}();

} // namespace
