// stdout and stderr on Cafe OS. newlib's console devices write nowhere by default; these
// send whole lines to OSConsoleWrite, which reaches the system log on hardware and Cemu's
// log.txt (with OS console logging on). The runtime's transcript and RT_LOG output go there.
#include <coreinit/debug.h>

#include <sys/iosupport.h>

#include <mutex>

namespace {

struct LineBuffer {
    std::mutex mutex;
    char text[512];
    size_t length = 0;

    void Flush() {
        if (length != 0) {
            OSConsoleWrite(text, length);
            length = 0;
        }
    }

    void Write(const char* data, size_t size) {
        std::lock_guard lock(mutex);
        for (size_t i = 0; i < size; ++i) {
            text[length++] = data[i];
            if (data[i] == '\n' || length == sizeof(text)) {
                Flush();
            }
        }
    }
};

LineBuffer g_stdout;
LineBuffer g_stderr;

ssize_t WriteStdout(struct _reent*, void*, const char* ptr, size_t len) {
    g_stdout.Write(ptr, len);
    return static_cast<ssize_t>(len);
}

ssize_t WriteStderr(struct _reent*, void*, const char* ptr, size_t len) {
    g_stderr.Write(ptr, len);
    return static_cast<ssize_t>(len);
}

// Constant-initialised, so they exist before any constructor runs.
constexpr devoptab_t g_stdoutDevice{.name = "stdout", .structSize = 0, .open_r = nullptr, .close_r = nullptr,
                                    .write_r = WriteStdout};
constexpr devoptab_t g_stderrDevice{.name = "stderr", .structSize = 0, .open_r = nullptr, .close_r = nullptr,
                                    .write_r = WriteStderr};

// Installed by a static constructor. wut runs constructors from the end of the list, so a
// prioritised one runs late and output from a few earlier initialisers is lost; everything
// from main() on reaches the log.
__attribute__((constructor)) void InstallConsole() {
    devoptab_list[STD_OUT] = &g_stdoutDevice;
    devoptab_list[STD_ERR] = &g_stderrDevice;
}

} // namespace
