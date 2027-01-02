#pragma once

#include <cstdio>
#include <cstdlib>
#include <string_view>

// ends the test at the first failure, also from a fiber, a second thread or a noexcept callback.
inline void Require(bool condition, std::string_view message, const char* file = __builtin_FILE(),
                    int line = __builtin_LINE()) {
    if (condition) return;
    std::fflush(stdout);
    std::fprintf(stderr, "%s:%d: %.*s\n", file, line, static_cast<int>(message.size()), message.data());
    std::_Exit(EXIT_FAILURE);
}

#define CHECK(...) Require(static_cast<bool>(__VA_ARGS__), #__VA_ARGS__)
