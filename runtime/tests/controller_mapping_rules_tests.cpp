#include "controller_mapping_rules.h"
#include "wheel_rules.h"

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

void CheckWheelSettings() {
    const auto edited = KeepSkippedBindings("id,Wheel,a:-a4,b:+a5,",
                                             "id,Wheel,a:b0,b:b1,leftx:a1~,x:b19,platform:Linux,crc:abcd,");
    Require(edited == "id,Wheel,a:-a4,b:+a5,leftx:a1~,x:b19,", "keep skipped steering and buttons");
    Require(KeepSkippedBindings("id,Wheel,a:b7,b:-a4,", "id,Wheel,x:b7,lefttrigger:a4~,leftx:a0,") ==
                "id,Wheel,a:b7,b:-a4,leftx:a0,", "do not duplicate a reassigned button or pedal");
    Require(KeepSkippedBindings("id,Wheel,a:-a4,", "id,Wheel,b:+a4,leftx:a0,") ==
                "id,Wheel,a:-a4,b:+a4,leftx:a0,", "keep the other half of a split pedal");
    const auto partial = KeepSkippedBindings("id,Wheel,a:-a4,", "id,Wheel,b:b1,leftx:a0,");
    const auto combined = KeepSkippedBindings("id,Wheel,a:-a4,", "id,Wheel,b:+a4,leftx:a0,");
    const auto buttons = "id,Wheel,a:b0,b:b1,";
    Require(IncompletePedals(partial, buttons, false) && IncompletePedals("id,Wheel,a:b0,b:a3~,", buttons, false) &&
            IncompletePedals("id,Wheel,b:+a3,", edited, false), "partial wheel mapping dropped a pedal");
    Require(!IncompletePedals(combined, buttons, false) && !IncompletePedals(edited, buttons, true) &&
            !IncompletePedals(buttons, edited, false), "complete pair rejected");
    Require(!IncompletePedals(partial, buttons, true) && !IncompletePedals(partial, partial, false),
            "intentional throttle and button pair rejected");
    const auto changeButton = KeepSkippedBindings("id,Wheel,b:b2,", partial);
    const auto changePedal = KeepSkippedBindings("id,Wheel,a:+a3,", partial);
    Require(!IncompletePedals(changeButton, partial, false) && !IncompletePedals(changePedal, partial, false) &&
            !IncompletePedals("id,Wheel,a:b2,b:a3~,", "id,Wheel,a:b1,b:+a3,", false),
            "edit to an existing pedal and button layout rejected");
    Require(IncompletePedals(changeButton, edited, false) && IncompletePedals("id,Wheel,a:b1,b:-a4,", partial, false),
            "accidental change to pedal roles accepted");
    Require(HasSteering(edited) && !HasSteering("id,Wheel,a:-a4,b:+a5,"), "steering required");
    Require(PedalActivated(-16384, -40000) && !PedalActivated(5000, -27000) &&
            !PedalActivated(10000, 10000) && PedalActivated(16383, 16383), "pedal activation point");
    using namespace wheel_ffb;
    const std::array<bool, kMaxTrackedAxes> resting = {false, true, true};
    const auto manualBrake = ResolvePedals({-1, 1}, resting, 3);
    Require(manualBrake.accelerator == 2 && manualBrake.brake == 1, "manual brake wins");
    const auto manualGas = ResolvePedals({2, -1}, resting, 3);
    Require(manualGas.accelerator == 2 && manualGas.brake == 1, "manual accelerator wins");
    const auto single = ResolvePedals({-1, 1}, resting, 2);
    Require(single.accelerator == -1 && single.brake == 1, "no automatic pedal overlap");
    const std::array<bool, kMaxTrackedAxes> clutch = {false, true, true, true};
    const auto ambiguous = ResolvePedals({-1, -1}, clutch, 4);
    Require(ambiguous.accelerator == -1 && ambiguous.brake == -1, "ambiguous pedal axes");
    const auto withGas = ResolvePedals({3, -1}, clutch, 4);
    const auto withBrake = ResolvePedals({-1, 2}, clutch, 4);
    Require(withGas.accelerator == 3 && withGas.brake == -1 &&
            withBrake.accelerator == -1 && withBrake.brake == 2, "clutch with one manual pedal");
    const auto configured = ResolvePedals({3, 2}, clutch, 4);
    Require(configured.accelerator == 3 && configured.brake == 2, "manual pedals with clutch");
    Require(UpdateMagnitude(0, 327) && UpdateMagnitude(655, 26), "low vibration levels");
    Require(!UpdateMagnitude(32000, 32001), "ignore negligible changes");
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

} // namespace

int main() {
    try {
        CheckTriggerAxisBinding();
        CheckSameDeviceGuid();
        CheckWheelSettings();
        CheckMappingGuid();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "controller_mapping_rules_tests failed: %s\n", error.what());
        return 1;
    }
    std::puts("controller_mapping_rules_tests passed");
    return 0;
}
