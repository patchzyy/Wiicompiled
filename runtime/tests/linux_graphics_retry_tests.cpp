#include "linux_graphics_retry.h"

#include <fcntl.h>
#include <string_view>

static LinuxGraphicsRetry retry;

int main(int argc, char** argv) {
    if (argc != 2) return 1;
    const bool abortTest = std::string_view(argv[1]) == "--abort";
    const auto signal = abortTest ? SIGABRT : SIGSEGV;
    if (fcntl(STDOUT_FILENO, F_GETFD) < 0) return 4;
    if (std::getenv("WIICOMPILED_GRAPHICS_RETRY")) {
        const auto* layers = std::getenv("VK_LOADER_LAYERS_DISABLE");
        sigset_t mask;
        sigprocmask(SIG_SETMASK, nullptr, &mask);
        const auto expected = abortTest ? "VK_LAYER_existing,~implicit~" : "~implicit~";
        if (!layers || std::string_view(layers) != expected || sigismember(&mask, signal)) return 2;
        retry.Arm(argv, -1, -1);
        retry.OnFault();
        return 0;
    }
    if (abortTest) {
        setenv("VK_LOADER_LAYERS_DISABLE", "VK_LAYER_existing", 1);
    } else {
        unsetenv("VK_LOADER_LAYERS_DISABLE");
    }
    LinuxGraphicsRetry done;
    done.Arm(argv, -1, -1);
    done.Disarm();
    done.OnFault();

    const int saved = dup(STDOUT_FILENO);
    close(STDOUT_FILENO);
    retry.Arm(argv, saved, -1);
    std::signal(signal, [](int) { retry.OnFault(); });
    std::raise(signal);
    return 3;
}
