// Wii Remote passthrough for the Wii U build. The PC build talks to real remotes over HID;
// here the emulated Bluetooth controller gets a host with no remotes attached, so the game
// sees none and plays with the GameCube-style pads (the GamePad and Pro Controllers).
#include "wiimote_host.h"

namespace Wiimote {
namespace {

class NoRemotesHost final : public Bluetooth::RemoteHost {
public:
    bool IsAttached(size_t) const override { return false; }
    bool ConsumeWake(size_t) override { return false; }
    bool PopInputReport(size_t, std::vector<uint8_t>&) override { return false; }
    void SendOutputReport(size_t, const uint8_t*, size_t) override {}
    void OnLinkStateChanged(size_t, Bluetooth::LinkState) override {}
    void OnGuestDisconnect(size_t) override {}
    void OnGuestInquiry(bool) override {}
    const char* DeviceName(size_t) const override { return "Nintendo RVL-CNT-01"; }
};

NoRemotesHost g_host;

} // namespace

void ConfigureSdlHints(bool) {}
void Initialize() {}
void Shutdown() {}
Bluetooth::RemoteHost& Host() { return g_host; }
SlotInfo Slot(size_t) { return {}; }
PairingInfo Pairing() { return {}; }
void StartPairing() {}
void Disconnect(size_t) {}
std::string PlatformNotice() { return "Wii Remotes are not supported on Wii U yet."; }
size_t WaitingRemotes() { return 0; }

} // namespace Wiimote
