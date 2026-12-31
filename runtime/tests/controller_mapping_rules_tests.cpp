#include "controller_mapping_rules.h"

#include <cstdio>
#include <stdexcept>
#include <string>

namespace {

using namespace controller_mapping_rules;

void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void CheckTriggerAxisBinding() {
    // Rests at the bottom of its range and rises when pulled: a full axis.
    Require(TriggerAxisBinding(4, -32768, 60000) == "a4", "full trigger");
    // Rests at the top and falls when pulled: an inverted full axis.
    Require(TriggerAxisBinding(4, 32767, -60000) == "a4~", "inverted full trigger");
    // Rests at centre (raphnet analog L/R): only the pulled half, so it reads 0 at rest.
    Require(TriggerAxisBinding(5, 0, 32767) == "+a5", "centred trigger pulled up");
    Require(TriggerAxisBinding(5, 120, -30000) == "-a5", "centred trigger pulled down");
    Require(TriggerAxisBinding(2, -16000, 20000) == "+a2", "near-centre rest");
    Require(TriggerAxisBinding(2, -16384, 40000) == "a2", "rest at the limit is an end");
}

void CheckSameDeviceGuid() {
    const std::string builtin = "030000009b2800008000000000000000";
    // What the wizard saved: name CRC and device version filled in.
    Require(SameDeviceGuid(builtin, "0300ab129b2800008000000020020000"), "crc and version ignored");
    Require(SameDeviceGuid(builtin, "030000009B2800008000000000000000"), "case ignored");
    Require(!SameDeviceGuid(builtin, "030000009b2800006200000000000000"), "other product");
    Require(!SameDeviceGuid(builtin, "050000009b2800008000000000000000"), "other bus");
    Require(!SameDeviceGuid(builtin, "030000009b2800008000000000006800"), "other driver");
    Require(!SameDeviceGuid(builtin, "030000009b28000080"), "short guid");
    Require(!SameDeviceGuid(builtin, ""), "empty guid");
}

void CheckMappingGuid() {
    Require(MappingGuid("030000009b2800008000000000000000,Raphnet,a:b1,") ==
                "030000009b2800008000000000000000",
            "guid field");
    Require(MappingGuid("no-comma") == "no-comma", "line without fields");
}

void CheckGamepadIds() {
    GamepadIds ids;
    const auto guid = [](uint32_t instance) { return instance == 12 ? "other" : "pad"; };
    ids.Refresh({11, 12, 8}, guid);
    Require(ids.Get(8) == "pad" && ids.Get(11) == "pad:2" && ids.Get(12) == "other", "sdl connection order");
    ids.Refresh({11, 12}, guid);
    Require(ids.Get(8).empty() && ids.Get(11) == "pad:2", "disconnect stole another player's input");
    ids.Refresh({11, 15}, guid);
    Require(ids.Get(15) == "pad" && ids.Get(11) == "pad:2", "reconnect lost the open position");
}

} // namespace

int main() {
    try {
        CheckTriggerAxisBinding();
        CheckSameDeviceGuid();
        CheckMappingGuid();
        CheckGamepadIds();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "controller_mapping_rules_tests failed: %s\n", error.what());
        return 1;
    }
    std::puts("controller_mapping_rules_tests passed");
    return 0;
}
