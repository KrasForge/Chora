#pragma once

#include "chora/core/error.h"

#include <cstdio>
#include <string>

inline int g_failures = 0;

#define CHECK(cond)                                                         \
    do {                                                                    \
        if (!(cond)) {                                                      \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
            ++g_failures;                                                   \
        }                                                                   \
    } while (0)

// Runs fn and returns the error code it was rejected with, or "" when it was accepted.
template <typename Fn>
std::string rejection(Fn&& fn) {
    try {
        fn();
    } catch (const chora::Error& e) {
        return e.code();
    }
    return {};
}

inline int finish(const char* name) {
    if (g_failures) std::printf("%d %s check(s) failed.\n", g_failures, name);
    else std::printf("%s: ok\n", name);
    return g_failures ? 1 : 0;
}
