#include "log_paths.h"

#include <stdexcept>

static void Check(const LogPaths::Filter& filter, const std::string& input, const std::string& expected) {
    for (size_t split = 0; split <= input.size(); ++split) {
        std::string pending;
        auto output = filter.Read(input.substr(0, split), pending);
        output += filter.Read(input.substr(split), pending, true);
        if (output != expected || !pending.empty()) throw std::runtime_error("incorrect log path");
    }
}

int main() {
    LogPaths::Filter windows(true);
    windows.AddHome(R"(C:\Users\Alice Smith)");
    windows.AddHome(R"(C:\Users\ALICES~1)");
    Check(windows, R"(C:\Users\Alice Smith-Games\foo)", R"(C:\Users\Alice Smith-Games\foo)");
    Check(windows, R"(C:\Users\Alice Smith, retrying)", "%USERPROFILE%, retrying");
    Check(windows, R"(C:\Users\Alice Smith,games\DATA)", R"(C:\Users\Alice Smith,games\DATA)");
    Check(windows, R"(C:/users/ALICE smith/Logs C:\Users\ALICES~1\Temp)", R"(%USERPROFILE%/Logs %USERPROFILE%\Temp)");
    Check(windows, R"(C:\\Users\\Alice Smith\\AppData)", R"(%USERPROFILE%\\AppData)");
    Check(windows, R"(D:\dev\Alice Smith\file.cpp)", "D:\\dev/<user>/file.cpp");
    LogPaths::Filter unixPaths(false);
    unixPaths.AddHome("/home/alice/");
    Check(unixPaths, "/home/alice-games/DATA", "/home/alice-games/DATA");
    Check(unixPaths, "/home/alice.bak/DATA", "/home/alice.bak/DATA");
    Check(unixPaths, "failed to load /home/alice, retrying", "failed to load ~, retrying");
    Check(unixPaths, "/home/alice,games/DATA", "/home/alice,games/DATA");
    Check(unixPaths, "/home/alice,/DATA", "/home/alice,/DATA");
    Check(unixPaths, "/home/alice,\n/home/alice,", "~,\n~,");
    Check(unixPaths, "/home/alice", "~");
    Check(unixPaths, "\"/home/alice\"\n/home/alice\n", "\"~\"\n~\n");
    unixPaths.AddHome("/root");
    unixPaths.AddHome("/");
    Check(unixPaths, "/root/file /rooted/file /root", "~/file /rooted/file ~");
    Check(unixPaths, "/home/alice/bin /home/Alice/ /tmp/alice/src", "~/bin /home/Alice/ /tmp/<user>/src");
    Check(unixPaths, "unchanged /home/al", "unchanged /home/al");
}
