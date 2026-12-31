#include "wiimote_platform.h"

#include <csignal>
#include <cstdlib>
#include <iostream>
#include <string_view>

namespace {
std::atomic<bool> cancel{false};
static_assert(std::atomic<bool>::is_always_lock_free);
}

int main(int argc, char** argv) {
    using namespace Wiimote::Platform;
    const char* address = std::getenv("DBUS_SYSTEM_BUS_ADDRESS");
    const std::string_view bus = address ? address : "";
    if (argc < 2 || !bus.starts_with("unix:path=/tmp/wiicompiled-") || !bus.ends_with("/bus") ||
        bus.find_first_of(";,") != bus.npos) {
        std::cerr << "Run this fixture through remote_pairing_linux.py on its private bus.\n";
        return EXIT_FAILURE;
    }
    std::signal(SIGUSR1, [](int) { cancel = true; });
    const auto before = Query();
    std::cout << before.pairing << before.powerOff << HasPairedRemote() << '\n';
    for (int i = 1; i < argc; ++i) {
        const std::string_view mode = argv[i];
        cancel = mode == "cancel";
        std::string status;
        const int connected = DiscoverAndPair(cancel, status, mode != "auto");
        const auto after = Query();
        std::cout << connected << after.pairing << after.powerOff << ' ' << status << '\n';
    }
}
