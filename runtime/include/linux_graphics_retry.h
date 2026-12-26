#pragma once

#include <atomic>
#include <csignal>
#include <cstdlib>
#include <ctime>
#include <string>
#include <string_view>
#include <sys/syscall.h>
#include <unistd.h>
#include <vector>

class LinuxGraphicsRetry {
public:
    struct Stream {
        int original;
        int transcript;
    };

    static constexpr auto Marker = "WIICOMPILED_GRAPHICS_RETRY";
    static constexpr auto Layers = "VK_LOADER_LAYERS_DISABLE";

    // keep the same run directory across exec, even across a second boundary
    static std::time_t RunStart() {
        static const auto start = [] {
            if (const char* marker = std::getenv(Marker)) {
                return static_cast<std::time_t>(std::strtoll(marker, nullptr, 10));
            }
            return std::time(nullptr);
        }();
        return start;
    }

    static std::string OriginalLayers(std::string layers) {
        constexpr std::string_view suffix = ",~implicit~";
        if (layers == "~implicit~") return {};
        if (layers.size() >= suffix.size() && layers.compare(layers.size() - suffix.size(), suffix.size(), suffix) == 0) {
            layers.resize(layers.size() - suffix.size());
        }
        return layers;
    }

    void Arm(char** args, Stream out, Stream err) {
        if (std::getenv(Marker)) return;

        constexpr std::string_view key = "VK_LOADER_LAYERS_DISABLE=";
        std::string disabled;
        if (const char* layers = std::getenv(Layers)) {
            disabled = layers;
            const auto list = "," + disabled + ",";
            if (list.find(",~implicit~,") != std::string::npos || list.find(",~all~,") != std::string::npos) return;
        }

        argv_ = args;
        out_ = out;
        err_ = err;
        for (char** entry = environ; *entry; ++entry) {
            if (std::string_view(*entry).substr(0, key.size()) != key) environment_.emplace_back(*entry);
        }
        if (!disabled.empty()) disabled += ',';
        environment_.emplace_back(std::string(key) + disabled + "~implicit~");
        const auto prefix = std::string(Marker) + "=" + std::to_string(RunStart()) + ":";
        segv_ = prefix + "SIGSEGV";
        bus_ = prefix + "SIGBUS";
        abort_ = prefix + "SIGABRT";
        for (auto& entry : environment_) envp_.push_back(entry.data());
        envp_.push_back(nullptr); // filled by the signal handler
        envp_.push_back(nullptr);
        armed_.store(true);
    }

    void Disarm() { armed_.store(false); }

    // signal context: restore the original streams before replacing the process
    void OnFault(int signal) noexcept {
        if (!armed_.exchange(false)) return;

        envp_[envp_.size() - 2] = signal == SIGABRT ? abort_.data() : signal == SIGBUS ? bus_.data() : segv_.data();
        if (out_.original >= 0) dup2(out_.original, STDOUT_FILENO);
        if (err_.original >= 0) dup2(err_.original, STDERR_FILENO);
#ifdef SYS_close_range
        syscall(SYS_close_range, 3u, ~0u, 4u /* CLOSE_RANGE_CLOEXEC */);
#endif
        sigset_t empty, previous;
        sigemptyset(&empty);
        sigprocmask(SIG_SETMASK, &empty, &previous);
        execve("/proc/self/exe", argv_, envp_.data());
        sigprocmask(SIG_SETMASK, &previous, nullptr);
        if (out_.transcript >= 0) dup2(out_.transcript, STDOUT_FILENO);
        if (err_.transcript >= 0) dup2(err_.transcript, STDERR_FILENO);
    }

private:
    static_assert(std::atomic<bool>::is_always_lock_free);
    std::atomic<bool> armed_{false};
    Stream out_{-1, -1};
    Stream err_{-1, -1};
    std::string segv_, bus_, abort_;
    char** argv_ = nullptr;
    std::vector<std::string> environment_;
    std::vector<char*> envp_;
};
