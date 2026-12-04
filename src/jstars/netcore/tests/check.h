// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// check.h -- minimal test helpers: CHECK counts every check; a test with zero checks fails; RESULT lines are the measured
// numbers the runner collects ("RESULT <key> <value>").
#pragma once

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace Check {
inline int g_checks = 0;
inline int g_failures = 0;
inline bool g_long = false;
inline void Init(int argc, char** argv) {
    for (int i = 1; i < argc; ++i)
        if (std::strcmp(argv[i], "--long") == 0)
            g_long = true;
}
inline int Finish(const char* name) {
    std::printf("%s: %d checks, %d failures\n", name, g_checks, g_failures);
    if (g_checks == 0) {
        std::printf("FAIL: zero checks ran\n");
        return 2;
    }
    return g_failures ? 1 : 0;
}
} // namespace Check

#define CHECK(cond, ...)                                                                                               \
    do {                                                                                                               \
        ++Check::g_checks;                                                                                             \
        if (!(cond)) {                                                                                                 \
            ++Check::g_failures;                                                                                       \
            std::printf("  CHECK FAILED %s:%d: %s -- ", __FILE__, __LINE__, #cond);                                    \
            std::printf(__VA_ARGS__);                                                                                  \
            std::printf("\n");                                                                                         \
        }                                                                                                              \
    } while (0)

#define RESULT(key, fmt, ...) std::printf("RESULT %s " fmt "\n", key, __VA_ARGS__)
