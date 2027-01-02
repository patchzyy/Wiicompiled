#include "runtime_config.h"
#include "test_check.h"

#include <optional>
#include <sstream>
#include <string>

namespace {
std::optional<toml::ordered_value> Update(const std::string& original, const char* section, const char* key,
                                          const char* value, std::string* text = nullptr) {
    const auto updated = RuntimeConfigFile::UpdateSettingText(original, section, key, value);
    if (!updated) return std::nullopt;
    if (text) *text = *updated;
    return toml::parse_str<toml::ordered_type_config>(*updated);
}
void SetsFps(const std::string& original, const char* message, int line = __builtin_LINE()) {
    const auto document = Update(original, "video", "show_fps", "true");
    Require(document && document->at("video").at("show_fps").as_boolean() &&
                document->at("video").as_table().size() == 1,
            message, __FILE__, line);
}
void SetsOffset(const std::string& original, const char* message, int line = __builtin_LINE()) {
    const auto document = Update(original, "controller.wii_accel_offsets", "x", "0.5");
    Require(document && document->at("controller").at("wii_accel_offsets").at("x").as_floating() == 0.5,
            message, __FILE__, line);
}
} // namespace

int main() {
    {
        using RuntimeConfigFile::ParseNetplayDirectory;
        const std::filesystem::path token("fixture"), path("session"), empty;
        Require(!ParseNetplayDirectory(nullptr, nullptr) &&
                ParseNetplayDirectory(token.c_str(), path.c_str()) == path &&
                ParseNetplayDirectory(nullptr, path.c_str()) == empty &&
                ParseNetplayDirectory(token.c_str(), nullptr) == empty &&
                ParseNetplayDirectory(empty.c_str(), path.c_str()) == empty &&
                ParseNetplayDirectory(token.c_str(), empty.c_str()) == empty,
                "partial netplay environment fell back to the offline profile");

        std::istringstream input(
            "[network]\nenabled=true\n[discord]\nenabled=true\n"
            "[paths]\noverlay_roots=['custom']\nretro_rewind_root='pack'\ndvd_root='disc'\n"
            "[video]\nwidescreen=false\nresolution_multiplier=2.0\nvsync=true\n"
            "frame_interpolation_fps=120\ngx_worker=true\ntexture_replacements=true\ntexture_dumps=true\n"
            "[audio]\nmix_worker=true\n[system]\nextra_memory=true\n"
            "[controller]\nwii_sensor_bar='above'\nwii_ir_sensitivity=5\nwii_speaker_volume=0\nwii_rumble=false\n");
        const auto offline = RuntimeConfigFile::ParseConfig(input);
        auto session = offline;
        RuntimeConfigFile::ApplyNetplayDefaults(session);
        Require(offline.loadError.empty() && offline.networkEnabled == true && offline.overlayRoots.size() == 1 &&
                session.networkEnabled == false && session.discordPresenceEnabled == false &&
                session.overlayRoots.empty() && !session.retroRewindRoot && session.textureReplacements == false &&
                session.textureDumps == false && session.extraMemory == true && session.gxWorker == false &&
                session.audioMixWorker == false && session.wiiSensorBarAbove == false &&
                session.wiiIrSensitivity == 3 && session.wiiSpeakerVolume == 0x59 && session.wiiRumble == true,
                "netplay inherited personalized console settings, workers or mods");
        Require(session.dvdRoot == "disc" && session.widescreen == false && session.resolutionMultiplier == 2.0f &&
                session.vsync == true && session.frameInterpolationFps == 120,
                "netplay changed the local game or display settings");
    }
    {
        std::istringstream input("[audio]\nvolume = 0.25\nps4_speaker_volume = 0.5\nps5_speaker_volume = 1\n"
                                 "[controller]\nwii_speaker_volume = 89\n");
        const auto config = RuntimeConfigFile::ParseConfig(input, "speakers.toml");
        Require(config.audioVolume == 0.25f && config.wiiSpeakerVolume == 89 &&
                config.speakerVolumes[0] == 0.5f && config.speakerVolumes[1] == 1.0f,
                "speaker gains were not independent");
        std::istringstream bad("[audio]\nps4_speaker_volume = true\nps5_speaker_volume = 2\n");
        const auto invalid = RuntimeConfigFile::ParseConfig(bad, "invalid.toml");
        for (const auto& gain : invalid.speakerVolumes) {
            Require(!gain, "invalid speaker gain accepted");
        }
    }
    for (const auto& [text, expected] : {std::pair<const char*, std::optional<bool>>{"[system]\nextra_memory=true\n", true},
                                         {"[system]\nextra_memory=false\n", false},
                                         {"[system]\nextra_memory='yes'\n", std::nullopt}, {"system=1\n", std::nullopt}, {"", std::nullopt}}) {
        std::istringstream input(text);
        const auto config = RuntimeConfigFile::ParseConfig(input);
        Require(config.extraMemory == expected && config.loadError.empty(), "extra_memory was read wrong");
    }
    {
        std::istringstream input("[controller]\nwii_remotes=true\nwii_pointer_1='mouse'\nwii_pointer_2='bar'\n");
        const auto config = RuntimeConfigFile::ParseConfig(input);
        Require(config.virtualRemotes[0].size() == 1 && config.virtualRemotes[0].at("pointer") == "mouse" &&
                config.virtualRemotes[1].at("pointer") == "bar",
                "physical pointer selection should work without a virtual extension");
    }
    {
        std::istringstream input("[controller]\nwii_pointer_1='mouse'\nwii_pad_first_1='true'\n");
        const auto config = RuntimeConfigFile::ParseConfig(input);
        Require(config.virtualRemotes[0].size() == 2 && config.virtualRemotes[0].at("pointer") == "mouse" &&
                config.virtualRemotes[0].at("pad_first") == "true", "a pad that comes first lost its pointer");
    }
    {
        std::istringstream input("[controller]\nwii_extension_1='nunchuk'\nwii_a_1='east,south'\n"
                                 "wii_point_left_1='left_stick_left'\nwii_b_1=45\nwii_b_2='west'\n"
                                 "gc_device_id_1='pad'\na_1='north'\nwii_remotes=true\n");
        const auto config = RuntimeConfigFile::ParseConfig(input);
        const auto& remote = config.virtualRemotes[0];
        Require(config.gamecubeDevices[0] == "pad" && remote.size() == 3 && remote.at("extension") == "nunchuk" &&
                remote.at("a") == "east,south" && remote.at("point_left") == "left_stick_left" &&
                config.virtualRemotes[1].at("b") == "west" &&
                config.controllerPortButtons[0][0] == "north", "virtual and gamecube bindings overlapped");
    }
    {
        std::istringstream input("[controller]\na_1='east,west'\nb_1='disabled'\nx='south'\ny_1='west'\nz_1='north'\n"
                                 "[wiiwizard_bindings]\na_1='east,west'\nb_1='disabled'\nx_1='south'\ny_1='east'\nz_2='north'\n");
        auto config = RuntimeConfigFile::ParseConfig(input);
        RuntimeConfigFile::ApplyNetplayDefaults(config);
        Require(config.launcherPlayerOneButtons == std::array<bool, 12>{true, true} &&
                config.controllerPortButtons[0][0] == "east,west" && config.controllerPortButtons[0][1] == "disabled",
                "only explicit p1 launcher bindings should override wii u pro defaults");
    }
    {
        std::istringstream input("[controller]\nwii_extension_3='classic'\nwii_device_id_3='pad:2'\n"
                                 "wii_classic_a_3='north'\ngc_device_id_4='pad'\na_4='south'\n"
                                 "wii_extension_5='remote'\nwii_extension_0='nunchuk'\ngc_device_id_14='bad'\n"
                                 "[wiiwizard_bindings]\nunassigned_gamepads=['pad:3','pad:4']\n");
        const auto config = RuntimeConfigFile::ParseConfig(input);
        const auto& ports = config.virtualRemotes;
        Require(ports[0].empty() && ports[1].empty() && ports[3].empty() && ports[2].size() == 3 &&
                ports[2].at("classic_a") == "north" && ports[2].at("device_id") == "pad:2" &&
                !config.gamecubeDevices[0] && config.gamecubeDevices[3] == "pad" &&
                config.unassignedGamepads == std::vector<std::string>{"pad:3", "pad:4"} &&
                config.controllerPortButtons[3][0] == "south", "sparse controller positions were lost");
    }
    for (const auto* text : {"[paths]\ndvd_root = \"D:\\Games\\DATA\"\n",
                             "[paths]\nnand_root = \"D:\\Games\\NAND\"\n",
#if defined(_WIN32)
                             "[paths]\nnand_root = \"D:\\nand\"\n",
                             "[paths]\ndvd_root = \"D:\\test\"\n",
#endif
                             "paths = { retro_rewind_root = 123 }\n", "[paths.retro_rewind_root]\n",
                             "[paths]\ndvd_root = 'a'\ndvd_root = 'b'\n",
                             "[paths]\ndvd_root = 1\n", "paths = false\n", "[[paths]]\n"}) {
        std::istringstream input(text);
        const auto config = RuntimeConfigFile::ParseConfig(input, "portable/Config.toml");
        Require(config.loadError.find("portable/Config.toml") != std::string::npos &&
                    config.loadError.find("line ") != std::string::npos &&
                    config.loadError.find("column ") != std::string::npos,
                "config error did not identify the file and location");
    }
    {
        std::istringstream input("[paths]\ndvd_root = \"D:\\\\Games\\\\DATA\"\nnand_root = 'D:\\Games\\NAND'\n");
        const auto config = RuntimeConfigFile::ParseConfig(input);
        Require(config.loadError.empty() && config.dvdRoot == "D:\\Games\\DATA" &&
                    config.nandRoot == "D:\\Games\\NAND", "valid Windows paths were rejected");
    }
    for (const auto* text : {"", "[video]\nshow_fps = false\n", "[paths]\nnand_root = 'missing'\n"}) {
        std::istringstream input(text);
        const auto config = RuntimeConfigFile::ParseConfig(input);
        Require(config.loadError.empty() && !config.dvdRoot, "missing path treated as bad TOML");
    }
    {
        std::istringstream input("[video]\nframe_interpolation_fps = 240\n");
        const RuntimeUserConfig config = RuntimeConfigFile::ParseConfig(input, "interp240.toml");
        Require(config.frameInterpolationFps == std::optional<uint32_t>{240u},
                "240 FPS frame interpolation setting was not loaded");
    }
    for (const uint32_t fps : {0u, 1u, 61u, 75u, 144u, 165u, 270u, 300u, 360u, 1000u}) {
        std::istringstream input("[video]\nframe_interpolation_fps = " + std::to_string(fps) + "\n");
        const RuntimeUserConfig config = RuntimeConfigFile::ParseConfig(input, "interp_high.toml");
        Require(config.frameInterpolationFps == std::optional<uint32_t>{fps},
                "frame interpolation setting was not loaded");
    }
    for (const uint32_t ahead : {0u, 50u, 100u, 101u}) {
        std::istringstream input("[video]\nframe_interpolation_ahead = " + std::to_string(ahead) + "\n");
        const RuntimeUserConfig config = RuntimeConfigFile::ParseConfig(input, "interp_ahead.toml");
        Require(config.frameInterpolationAhead == (ahead <= 100 ? std::optional<uint32_t>{ahead} : std::nullopt),
                "how far pictures are ahead was not loaded, or too much was accepted");
    }
    for (const uint32_t fps : {2u, 30u, 60u, 1001u}) {
        // No more than the game's own rate, or absurd.
        std::istringstream input("[video]\nframe_interpolation_fps = " + std::to_string(fps) + "\n");
        const RuntimeUserConfig config = RuntimeConfigFile::ParseConfig(input, "interp_bad.toml");
        Require(!config.frameInterpolationFps, "unsupported frame interpolation rate was accepted");
    }
    {
        std::istringstream input("[video]\ndebug_overlay = true\n");
        const RuntimeUserConfig config = RuntimeConfigFile::ParseConfig(input, "debug_overlay.toml");
        Require(config.debugOverlay == std::optional<bool>{true}, "debug overlay setting was not loaded");
    }
    {
        std::istringstream input("[video]\ndebug_overlay = \"yes\"\n");
        const RuntimeUserConfig config = RuntimeConfigFile::ParseConfig(input, "debug_overlay_bad.toml");
        Require(!config.debugOverlay, "invalid debug overlay setting was accepted");
    }
    {
        std::istringstream input("[video]\ndebug_options = true\n");
        const RuntimeUserConfig config = RuntimeConfigFile::ParseConfig(input, "debug_options.toml");
        Require(config.debugOptions == std::optional<bool>{true}, "debug options flag was not loaded");
    }
    {
        // Hidden by default: the flag is absent unless hand-edited in.
        std::istringstream input("[video]\ndebug_overlay = true\n");
        const RuntimeUserConfig config = RuntimeConfigFile::ParseConfig(input, "debug_options_absent.toml");
        Require(!config.debugOptions, "debug options flag appeared without being set");
    }
    {
        std::istringstream input("[video]\nmetalfx_spatial_upscaling = true\n");
        const RuntimeUserConfig config = RuntimeConfigFile::ParseConfig(input, "enabled.toml");
        Require(config.metalFxSpatialUpscaling == std::optional<bool>{true},
                "valid MetalFX setting was not loaded");
    }
    {
        std::istringstream input("[video]\nmetalfx_spatial_upscaling = false\n");
        const RuntimeUserConfig config = RuntimeConfigFile::ParseConfig(input, "disabled.toml");
        Require(config.metalFxSpatialUpscaling == std::optional<bool>{false},
                "false MetalFX setting was not loaded");
    }
    {
        std::istringstream input("[video]\nmetalfx_spatial_upscaling = \"yes\"\n");
        const RuntimeUserConfig config = RuntimeConfigFile::ParseConfig(input, "invalid.toml");
        Require(!config.metalFxSpatialUpscaling, "invalid MetalFX setting was accepted");
    }
    {
        std::istringstream input("[video]\nwidescreen = false\nforce_16_9 = true\n");
        const RuntimeUserConfig config = RuntimeConfigFile::ParseConfig(input, "legacy.toml");
        Require(config.forceAspect == std::optional<bool>{true} &&
                    config.widescreen == std::optional<bool>{true} && config.legacyForceAspect,
                "legacy force_16_9 did not force a 16:9 game");
    }
    {
        std::istringstream input("[video]\nwidescreen = false\nforce_aspect = true\nforce_16_9 = true\n");
        const RuntimeUserConfig config = RuntimeConfigFile::ParseConfig(input, "migrated.toml");
        Require(config.forceAspect == std::optional<bool>{true} &&
                    config.widescreen == std::optional<bool>{false} && !config.legacyForceAspect,
                "legacy force_16_9 overrode force_aspect");
    }
    {
        std::istringstream input("[controller]\nmotion_trick = true\nmotion_trick_sensitivity = 5\n");
        const RuntimeUserConfig config = RuntimeConfigFile::ParseConfig(input, "motion.toml");
        Require(config.motionTrick == std::optional<bool>{true} &&
                    config.motionTrickSensitivity == std::optional<int32_t>{5},
                "shake to trick settings were not loaded");
    }
    {
        std::istringstream input("[controller]\nmotion_trick_sensitivity = 9\n");
        const RuntimeUserConfig config = RuntimeConfigFile::ParseConfig(input, "motion-range.toml");
        Require(!config.motionTrick && !config.motionTrickSensitivity,
                "out of range shake to trick sensitivity was accepted");
    }
    {
        std::istringstream input("[controller]\nsteam_input_override = false\nsteam_input_app_id = 1234\n");
        const RuntimeUserConfig config = RuntimeConfigFile::ParseConfig(input, "steam.toml");
        Require(config.steamInputOverride == std::optional<bool>{false} &&
                    config.steamInputAppId == std::optional<uint32_t>{1234},
                "Steam Input settings were not loaded");
    }
    {
        std::istringstream input("[controller]\nsteam_input_app_id = 0\n");
        const RuntimeUserConfig config = RuntimeConfigFile::ParseConfig(input, "steam-zero.toml");
        Require(!config.steamInputAppId, "zero Steam Input app id was accepted");
    }
    SetsFps("[video]\nshow_fps = false\n", "bare key was not replaced");
    SetsFps("[video]\n\"show_fps\" = false\n", "basic-quoted key was not replaced");
    SetsFps("[video]\n'show_fps'=false\n", "literal-quoted key was not replaced");
    SetsFps("[video]\n\"show\\u005Ffps\" = false\n", "escaped key was not replaced");
    SetsFps("[\"video\"]\n  show_fps = false\n", "quoted table header was not matched");
    SetsFps("[video]\nshow_fps = [\n  1,\n]\n", "multi-line value was not replaced");
    SetsFps("[video]\n", "missing key was not created");
    SetsFps("", "missing table was not created");
    {
        std::string text;
        const auto document = Update("# top\nfoo = 1\n\n[video]\nzzz = 2 # keep\nshow_fps = false # note\naaa = 3\n\n"
                                     "[audio]\nshow_fps = 1\n",
                                     "video", "show_fps", "true", &text);
        Require(document && document->at("foo").as_integer() == 1 &&
                    document->at("audio").at("show_fps").as_integer() == 1 &&
                    document->at("video").at("zzz").as_integer() == 2 &&
                    document->at("video").at("aaa").as_integer() == 3 &&
                    document->at("video").at("show_fps").as_boolean(),
                "unrelated settings were not preserved");
        const size_t zzz = text.find("zzz"), fps = text.find("show_fps"), aaa = text.find("aaa");
        Require(text.find("# top") != std::string::npos && text.find("# keep") != std::string::npos &&
                    text.find("# note") != std::string::npos && zzz < fps && fps < aaa,
                "comments or key order were not preserved");
    }
    Require(!RuntimeConfigFile::UpdateSettingText("[video]\nshow_fps = 1\nshow_fps = 2\n", "video", "show_fps", "true"),
            "a document with a duplicate key was rewritten");
    Require(!RuntimeConfigFile::UpdateSettingText("[video\nshow_fps = 1\n", "video", "show_fps", "true"),
            "an unparseable document was rewritten");
    SetsOffset("[controller]\nrumble = true\n\n[controller.wii_accel_offsets]\nx = 0.1\ny = 2\n",
               "key in an existing nested table was not replaced");
    SetsOffset("[controller.wii_accel_offsets]\ny = 2\n", "key was not added to a nested table");
    SetsOffset("[controller]\nrumble = true\n", "missing nested table was not created");
    SetsOffset("[controller.\"wii_accel_offsets\"]\nx = 0.1\n", "quoted nested header was not matched");
    SetsOffset("[controller]\nwii_accel_offsets.y = 2\n", "dotted-key table was not extended");
    SetsOffset("controller.wii_accel_offsets.y = 2\n", "root-level dotted table was not extended");
    Require(!RuntimeConfigFile::UpdateSettingText("controller = \"custom\"\n", "controller.wii_accel_offsets",
                                                  "x", "0.5"),
            "a scalar was replaced by a table");
    {
        const auto document = Update("[video.advanced]\nfoo = 1\n", "video", "show_fps", "true");
        Require(document && document->at("video").at("show_fps").as_boolean() &&
                    document->at("video").at("advanced").at("foo").as_integer() == 1,
                "key was not added to an implicit table");
    }
    {
        std::istringstream input("[controller]\na_1 = \"south\"\nright_4 = \"east\"\nl_2 = \"west\"\n"
                                 "a_0 = \"north\"\na_5 = \"north\"\nnotabutton_1 = \"south\"\n"
                                 "a_x = \"south\"\na_3 = 1\n");
        const RuntimeUserConfig config = RuntimeConfigFile::ParseConfig(input, "ports.toml");
        Require(config.controllerPortButtons[0][0] == std::optional<std::string>{"south"} &&
                    config.controllerPortButtons[3][11] == std::optional<std::string>{"east"} &&
                    config.controllerPortButtons[1][6] == std::optional<std::string>{"west"},
                "valid per-port button overrides were not loaded");
        size_t setCount = 0;
        for (const auto& portButtons : config.controllerPortButtons)
            for (const auto& button : portButtons)
                if (button) ++setCount;
        Require(setCount == 3, "out-of-range, non-string, or unknown per-port keys were accepted");
    }
    {
        std::istringstream input("[controller]\na = \"west\"\na_1 = \"south\"\nb_2 = \"east\"\n");
        const RuntimeUserConfig config = RuntimeConfigFile::ParseConfig(input, "ports-fallback.toml");
        Require(config.controllerButtons[0] == std::optional<std::string>{"west"} &&
                    config.controllerPortButtons[0][0] == std::optional<std::string>{"south"} &&
                    config.controllerPortButtons[1][1] == std::optional<std::string>{"east"},
                "shared and per-port button bindings were not kept apart");
    }
    Require(RuntimeConfigFile::PortControllerButtonKey(0, 0) == "a_1" &&
                RuntimeConfigFile::PortControllerButtonKey(3, 11) == "right_4" &&
                RuntimeConfigFile::PortControllerButtonKey(4, 0).empty() &&
                RuntimeConfigFile::PortControllerButtonKey(0, 12).empty(),
            "per-port button key layout is wrong");
    return 0;
}
