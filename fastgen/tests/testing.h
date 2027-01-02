// what every test shares
#pragma once
#include "ir.h"
#include "target.h"
#include <cstdio>
#include <initializer_list>
#include <stdexcept>
#include <utility>

inline void check(bool good, const std::string &why) {
    if (!good)
        throw std::runtime_error(why);
}

// runs something that has to be refused, and returns the reason
template <class F> std::string rejected(const std::string &what, F action) {
    try {
        action();
    } catch (const Bail &bail) {
        return bail.why;
    } catch (const std::runtime_error &error) {
        return error.what();
    }
    throw std::runtime_error("accepted " + what);
}

// another target for as long as this lives
struct System {
    const bool windows = g_windows, arm64 = g_arm64, macos = g_macos;
    explicit System(bool onWindows, bool onArm64 = false, bool onMacos = false) {
        g_windows = onWindows;
        g_arm64 = onArm64;
        g_macos = onMacos;
    }
    ~System() {
        g_windows = windows;
        g_arm64 = arm64;
        g_macos = macos;
    }
};

// returns how many failed
inline int runTests(std::initializer_list<std::pair<const char *, void (*)()>> tests) {
    int failed = 0;
    for (auto [name, test] : tests) {
        std::string error;
        try {
            test();
        } catch (const Bail &bail) {
            error = "refused: " + bail.why;
        } catch (const std::exception &problem) {
            error = problem.what();
        }
        if (error.empty())
            std::printf("ok: %s\n", name);
        else
            std::printf("failed: %s: %s\n", name, error.c_str());
        std::fflush(stdout);
        failed += !error.empty();
    }
    return failed;
}
