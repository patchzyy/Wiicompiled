#pragma once

#include <atomic>
#include <csignal>
#include <cstdlib>
#include <string>
#include <string_view>
#include <sys/syscall.h>
#include <unistd.h>
#include <vector>

class LinuxGraphicsRetry {
public:
    void Arm(char** args, int savedOut, int savedErr) {
        if (std::getenv("WIICOMPILED_GRAPHICS_RETRY")) return;

        constexpr std::string_view key = "VK_LOADER_LAYERS_DISABLE=";
        std::string disabled;
        if (const char* layers = std::getenv("VK_LOADER_LAYERS_DISABLE")) {
            disabled = layers;
            if (disabled == "~implicit~" || disabled == "~all~") return;
        }

        argv_ = args;
        out_ = savedOut;
        err_ = savedErr;
        for (char** entry = environ; *entry; ++entry) {
            if (std::string_view(*entry).substr(0, key.size()) != key) environment_.emplace_back(*entry);
        }
        if (!disabled.empty()) disabled += ',';
        environment_.emplace_back(std::string(key) + disabled + "~implicit~");
        environment_.emplace_back("WIICOMPILED_GRAPHICS_RETRY=1");
        for (auto& entry : environment_) envp_.push_back(entry.data());
        envp_.push_back(nullptr);
        armed_.store(true);
    }

    void Disarm() { armed_.store(false); }

    // signal context: restore the original streams before replacing the process
    void OnFault() noexcept {
        if (!armed_.exchange(false)) return;

        if (out_ >= 0) dup2(out_, STDOUT_FILENO);
        if (err_ >= 0) dup2(err_, STDERR_FILENO);
#ifdef SYS_close_range
        syscall(SYS_close_range, 3u, ~0u, 4u /* CLOSE_RANGE_CLOEXEC */);
#endif
        sigset_t empty;
        sigemptyset(&empty);
        sigprocmask(SIG_SETMASK, &empty, nullptr);
        execve("/proc/self/exe", argv_, envp_.data());
    }

private:
    static_assert(std::atomic<bool>::is_always_lock_free);
    std::atomic<bool> armed_{false};
    int out_ = -1;
    int err_ = -1;
    char** argv_ = nullptr;
    std::vector<std::string> environment_;
    std::vector<char*> envp_;
};
