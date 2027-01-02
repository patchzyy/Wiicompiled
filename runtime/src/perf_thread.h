#pragma once

#include <cstdint>
#include <cstdlib>
#include <mutex>

#if defined(_WIN32)
#include <windows.h>
#elif defined(__linux__)
#include <linux/perf_event.h>
#include <pthread.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace PerfStats {

struct ThreadSample {
    int64_t cpuNs = -1;
    int64_t ticks = -1;
    int64_t instructions = -1;
};

// sample all three clocks at the same present, even when a worker is still busy.
class ThreadMeter {
public:
    struct Registration {
        explicit Registration(ThreadMeter& meter) noexcept : m_meter(meter) {
            std::lock_guard lock(meter.m_mutex);
            meter.Start();
        }
        ~Registration() {
            std::lock_guard lock(m_meter.m_mutex);
            m_meter.Stop();
        }
        Registration(const Registration&) = delete;
        Registration& operator=(const Registration&) = delete;

    private:
        ThreadMeter& m_meter;
    };

    ThreadSample Read() noexcept {
        std::lock_guard lock(m_mutex);
        ThreadSample sample;
#if defined(_WIN32)
        FILETIME created{}, exited{}, kernel{}, user{};
        ULONG64 ticks = 0;
        if (m_thread && GetThreadTimes(m_thread, &created, &exited, &kernel, &user) &&
            QueryThreadCycleTime(m_thread, &ticks)) {
            const auto time = [](FILETIME t) {
                return (static_cast<int64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime;
            };
            sample.cpuNs = (time(kernel) + time(user)) * 100;
            sample.ticks = static_cast<int64_t>(ticks);
        }
        PERFORMANCE_DATA data{};
        data.Size = sizeof(data);
        data.Version = PERFORMANCE_DATA_VERSION;
        if (m_profile && ReadThreadProfilingData(m_profile, READ_THREAD_PROFILING_FLAG_HARDWARE_COUNTERS,
                                                &data) == ERROR_SUCCESS && data.HwCountersCount == 1) {
            sample.instructions = static_cast<int64_t>(data.HwCounters[m_slot].Value);
        }
#elif defined(__linux__)
        timespec ts{};
        if (m_active && clock_gettime(m_clock, &ts) == 0) {
            sample.cpuNs = static_cast<int64_t>(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
            sample.ticks = sample.cpuNs;
        }
        int64_t count;
        if (m_fd >= 0 && read(m_fd, &count, sizeof(count)) == sizeof(count)) {
            sample.instructions = count;
        }
#endif
        return sample;
    }

private:
    void Start() noexcept {
#if defined(_WIN32)
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &m_thread,
                        THREAD_QUERY_INFORMATION, FALSE, 0);
        // this index must be configured for instructions retired on the test machine.
        if (const char* value = std::getenv("MKW_INSTRUCTION_COUNTER")) {
            char* end;
            const long slot = std::strtol(value, &end, 10);
            if (end != value && !*end && slot >= 0 && slot < MAX_HW_COUNTERS) {
                m_slot = static_cast<unsigned>(slot);
                if (EnableThreadProfiling(GetCurrentThread(), 0, 1ULL << m_slot, &m_profile) != ERROR_SUCCESS) {
                    m_profile = nullptr;
                }
            }
        }
#elif defined(__linux__)
        m_active = pthread_getcpuclockid(pthread_self(), &m_clock) == 0;
        perf_event_attr event{};
        event.type = PERF_TYPE_HARDWARE;
        event.size = sizeof(event);
        event.config = PERF_COUNT_HW_INSTRUCTIONS;
        event.pinned = 1;
        event.exclude_kernel = 1;
        event.exclude_hv = 1;
        m_fd = static_cast<int>(syscall(SYS_perf_event_open, &event, 0, -1, -1, PERF_FLAG_FD_CLOEXEC));
#endif
    }

    void Stop() noexcept {
#if defined(_WIN32)
        if (m_profile) DisableThreadProfiling(m_profile);
        if (m_thread) CloseHandle(m_thread);
        m_profile = m_thread = nullptr;
#elif defined(__linux__)
        if (m_fd >= 0) close(m_fd);
        m_fd = -1;
        m_active = false;
#endif
    }

    std::mutex m_mutex;
#if defined(_WIN32)
    HANDLE m_thread = nullptr;
    HANDLE m_profile = nullptr;
    unsigned m_slot = 0;
#elif defined(__linux__)
    clockid_t m_clock{};
    bool m_active = false;
    int m_fd = -1;
#endif
};

} // namespace PerfStats
