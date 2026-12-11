#include "platform/host_platform.h"

#include <cstdlib>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shlobj.h>
#else
#include <unistd.h>
#endif

#if defined(__WIIU__)
#include <mutex>
#include <coreinit/core.h>
#include <coreinit/thread.h>
#include <cstdio>
#endif

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#include <pwd.h>
#endif

namespace RuntimePlatform {

std::optional<std::filesystem::path> ExecutableDirectory() noexcept {
#if defined(_WIN32)
    std::wstring buffer(MAX_PATH, L'\0');
    for (;;) {
        const DWORD length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (length == 0) {
            return std::nullopt;
        }
        if (length < buffer.size() - 1) {
            buffer.resize(length);
            return std::filesystem::path(buffer).parent_path();
        }
        buffer.resize(buffer.size() * 2);
    }
#elif defined(__APPLE__)
    uint32_t size = 0;
    if (_NSGetExecutablePath(nullptr, &size) != -1 || size == 0) {
        return std::nullopt;
    }
    std::string path(size, '\0');
    if (_NSGetExecutablePath(path.data(), &size) != 0) {
        return std::nullopt;
    }
    path.resize(std::char_traits<char>::length(path.c_str()));
    std::error_code ec;
    const auto resolved = std::filesystem::weakly_canonical(path, ec);
    return (ec ? std::filesystem::path(path) : resolved).parent_path();
#elif defined(__WIIU__)
    // The .rpx/.wuhb cannot see its own path; the app's files live in its SD card folder.
    // wut makes "fs:" the default device, so this is sd:/wiiu/apps/Wiicompiled.
    return std::filesystem::path("/vol/external01/wiiu/apps/Wiicompiled");
#elif defined(__linux__)
    std::vector<char> buffer(256);
    for (;;) {
        const auto length = ::readlink("/proc/self/exe", buffer.data(), buffer.size());
        if (length < 0) {
            return std::nullopt;
        }
        if (static_cast<std::size_t>(length) < buffer.size()) {
            return std::filesystem::path(std::string(buffer.data(), length)).parent_path();
        }
        buffer.resize(buffer.size() * 2);
    }
#else
    return std::nullopt;
#endif
}

std::filesystem::path ApplicationDataDirectory(std::string_view applicationName) {
#if defined(_WIN32)
    PWSTR rawPath = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE, nullptr, &rawPath)) && rawPath) {
        const std::filesystem::path directory = std::filesystem::path(rawPath) / applicationName;
        CoTaskMemFree(rawPath);
        return directory;
    }
#elif defined(__APPLE__)
    if (const char* home = std::getenv("HOME"); home && *home) {
        return std::filesystem::path(home) / "Library" / "Application Support" / applicationName;
    }
    if (const passwd* user = getpwuid(getuid()); user && user->pw_dir && *user->pw_dir) {
        return std::filesystem::path(user->pw_dir) / "Library" / "Application Support" / applicationName;
    }
#elif defined(__WIIU__)
    // One folder on the SD card holds the app, its settings and its saves.
    (void)applicationName;
    return *ExecutableDirectory();
#endif
    return std::filesystem::current_path() / applicationName;
}

std::filesystem::path LogDirectory(std::string_view applicationName) {
    return ApplicationDataDirectory(applicationName) / "Logs";
}

uint64_t CurrentProcessId() noexcept {
#if defined(_WIN32)
    return static_cast<uint64_t>(::GetCurrentProcessId());
#else
    return static_cast<uint64_t>(::getpid());
#endif
}

void NameCurrentThread(const char* name) noexcept {
#if defined(__WIIU__)
    OSSetThreadName(OSGetCurrentThread(), name);
    std::fprintf(stderr, "[thread] '%s' runs on core %u at priority %d\n", name, OSGetCoreId(),
                 OSGetThreadPriority(OSGetCurrentThread()));
#elif defined(_WIN32)
    const std::wstring wide(name, name + std::char_traits<char>::length(name));
    SetThreadDescription(GetCurrentThread(), wide.c_str());
#else
    (void)name;
#endif
}

#if defined(__WIIU__)
namespace {
std::mutex g_coreScopeMutex;
OSThread* g_coreScopeOwner = nullptr; // written under g_coreScopeMutex; read by the owner only
uint32_t g_coreScopeAffinity = 0;
int32_t g_coreScopePriority = -1;
} // namespace

ThreadPlacementScope::ThreadPlacementScope(int core, int priority) noexcept {
    g_coreScopeMutex.lock();
    g_coreScopeOwner = OSGetCurrentThread();
    g_coreScopeAffinity = core >= 0 && core < 3 ? 1u << core : 0;
    g_coreScopePriority = priority >= 0 && priority <= 31 ? priority : -1;
}

ThreadPlacementScope::~ThreadPlacementScope() {
    g_coreScopeOwner = nullptr;
    g_coreScopeMutex.unlock();
}
#else
ThreadPlacementScope::ThreadPlacementScope(int, int) noexcept {}
ThreadPlacementScope::~ThreadPlacementScope() = default;
#endif

} // namespace RuntimePlatform

#if defined(__WIIU__)
// wut starts every std::thread through OSCreateThread with any-core affinity (linked with
// --wrap=OSCreateThread). Inside a ThreadPlacementScope the thread gets the scope's core and
// priority instead.
extern "C" BOOL __real_OSCreateThread(OSThread* thread, OSThreadEntryPointFn entry, int32_t argc, void* argv,
                                      void* stack, uint32_t stackSize, int32_t priority,
                                      OSThreadAttributes attributes);

extern "C" BOOL __wrap_OSCreateThread(OSThread* thread, OSThreadEntryPointFn entry, int32_t argc, void* argv,
                                      void* stack, uint32_t stackSize, int32_t priority,
                                      OSThreadAttributes attributes) {
    if (RuntimePlatform::g_coreScopeOwner == OSGetCurrentThread()) {
        if (RuntimePlatform::g_coreScopeAffinity != 0) {
            attributes = static_cast<OSThreadAttributes>(
                (static_cast<uint32_t>(attributes) & ~static_cast<uint32_t>(OS_THREAD_ATTRIB_AFFINITY_ANY)) |
                RuntimePlatform::g_coreScopeAffinity);
        }
        if (RuntimePlatform::g_coreScopePriority >= 0) {
            priority = RuntimePlatform::g_coreScopePriority;
        }
    }
    return __real_OSCreateThread(thread, entry, argc, argv, stack, stackSize, priority, attributes);
}
#endif
