#include "linux_graphics_retry.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <string_view>

static LinuxGraphicsRetry retry;

static int FailedExec(char** argv) {
    if (unsetenv(LinuxGraphicsRetry::Marker) || unsetenv(LinuxGraphicsRetry::Layers)) return 10;
    // a single oversized argument forces execve to return e2big
    std::string oversized(3 * 1024 * 1024, 'x');
    char* args[] = {argv[0], oversized.data(), nullptr};
    int pipeFds[2];
    if (pipe(pipeFds)) return 5;
    // start on the original streams so a skipped retry cannot pass the restoration check
    retry.Arm(args, {STDOUT_FILENO, pipeFds[1]}, {STDERR_FILENO, pipeFds[1]});
    retry.OnFault(SIGSEGV);
    struct stat expected{}, out{}, err{};
    if (fstat(pipeFds[1], &expected) || fstat(STDOUT_FILENO, &out) || fstat(STDERR_FILENO, &err)) return 6;
    return out.st_ino == expected.st_ino && err.st_ino == expected.st_ino ? 0 : 7;
}

int main(int argc, char** argv) {
    if (argc != 2) return 1;
    if (std::string_view(argv[1]) == "--failed-exec") return FailedExec(argv);
    const bool abortTest = std::string_view(argv[1]) == "--abort";
    const auto signal = abortTest ? SIGABRT : SIGSEGV;
    if (fcntl(STDOUT_FILENO, F_GETFD) < 0) return 4;
    if (const char* marker = std::getenv("WIICOMPILED_GRAPHICS_RETRY")) {
        const auto* layers = std::getenv("VK_LOADER_LAYERS_DISABLE");
        sigset_t mask;
        sigprocmask(SIG_SETMASK, nullptr, &mask);
        const auto expected = abortTest ? "VK_LAYER_existing,~implicit~" : "~implicit~";
        if (!layers || std::string_view(layers) != expected || sigismember(&mask, signal)) return 2;
        const char* original = std::getenv("TEST_ORIGINAL_START");
        if (!original || std::to_string(LinuxGraphicsRetry::RunStart()) != original ||
            marker != std::string(original) + (abortTest ? ":SIGABRT" : ":SIGSEGV")) return 8;
        if (LinuxGraphicsRetry::OriginalLayers(layers) != (abortTest ? "VK_LAYER_existing" : "")) return 9;
        retry.Arm(argv, {-1, -1}, {-1, -1});
        retry.OnFault(signal);
        return 0;
    }
    for (const char* layers : {"VK_LAYER_existing,~implicit~", "~all~,VK_LAYER_existing"}) {
        setenv("VK_LOADER_LAYERS_DISABLE", layers, 1);
        LinuxGraphicsRetry disabled;
        disabled.Arm(argv, {-1, -1}, {-1, -1});
        disabled.OnFault(SIGBUS);
    }
    if (abortTest) {
        setenv("VK_LOADER_LAYERS_DISABLE", "VK_LAYER_existing", 1);
    } else {
        unsetenv("VK_LOADER_LAYERS_DISABLE");
    }
    setenv("TEST_ORIGINAL_START", std::to_string(LinuxGraphicsRetry::RunStart()).c_str(), 1);
    LinuxGraphicsRetry done;
    done.Arm(argv, {-1, -1}, {-1, -1});
    done.Disarm();
    done.OnFault(signal);

    const int saved = dup(STDOUT_FILENO);
    close(STDOUT_FILENO);
    retry.Arm(argv, {saved, -1}, {-1, -1});
    std::signal(signal, [](int sig) { retry.OnFault(sig); });
    std::raise(signal);
    return 3;
}
