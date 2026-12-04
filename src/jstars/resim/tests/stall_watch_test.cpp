// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Stall watch (stall_watch.h): the thread sampler behind the dump logged when frames stop with no log line
// (runs 20261204-114823 / 115906). A thread blocked in a wait and a thread spinning are sampled: each is found by its
// name, its RIP or a return address on its stack points into the function it is stuck in, and every sampled thread
// runs on afterwards (the sampler resumes what it suspends).
//
// Test-Resim.ps1 compiles only resim_driver.cpp in its resim library group, so stall_watch.cpp is included here (its
// host-test build leaves out the watchdog thread and the emulator's logging).

#define JSTARS_STALL_WATCH_HOST_TEST 1

#include <atomic>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include "jstars/netcore/tests/check.h"
#include "jstars/resim/stall_watch.cpp" // NOLINT: see the header comment

#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

using namespace JStars::Resim;

namespace {

std::atomic<u64> g_spins{0};
std::atomic<bool> g_stop{false};
std::atomic<int> g_ready{0};

__declspec(noinline) void StuckInWait(HANDLE ev) {
    g_ready.fetch_add(1);
    WaitForSingleObject(ev, INFINITE);
    g_spins.fetch_add(0); // keeps a return address into this function on the stack
}

__declspec(noinline) void Spinning() {
    g_ready.fetch_add(1);
    while (!g_stop.load(std::memory_order_relaxed)) {
        g_spins.fetch_add(1, std::memory_order_relaxed);
    }
}

bool InFunction(u64 addr, const void* fn) {
    const u64 f = reinterpret_cast<u64>(fn);
    return addr >= f && addr < f + 512;
}

std::string NameInTest(u64 addr, bool* known) {
    HMODULE mod = nullptr;
    *known = GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                reinterpret_cast<LPCWSTR>(addr), &mod) &&
             mod == GetModuleHandleW(nullptr);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%s%#llx", *known ? "test+" : "",
                  static_cast<unsigned long long>(*known ? addr - reinterpret_cast<u64>(mod) : addr));
    return buf;
}

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::thread waiter([ev] {
        SetThreadDescription(GetCurrentThread(), L"stall_test_waiter");
        StuckInWait(ev);
    });
    std::thread spinner([] {
        SetThreadDescription(GetCurrentThread(), L"stall_test_spinner");
        Spinning();
    });
    while (g_ready.load() < 2) {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    for (int round = 0; round < 3; ++round) {
        std::vector<StallWatch::ThreadSample> threads;
        CHECK(StallWatch::SampleThreads(&threads), "sampling failed");
        const StallWatch::ThreadSample* w = nullptr;
        const StallWatch::ThreadSample* sp = nullptr;
        for (const auto& t : threads) {
            CHECK(t.tid != GetCurrentThreadId(), "the sampling thread sampled itself");
            if (t.name == "stall_test_waiter") {
                w = &t;
            } else if (t.name == "stall_test_spinner") {
                sp = &t;
            }
        }
        CHECK(w != nullptr && sp != nullptr, "threads not found by name (%zu sampled)", threads.size());
        if (w == nullptr || sp == nullptr) {
            break;
        }
        bool waiter_frame = false;
        for (u32 i = 0; i < w->stack_words; ++i) {
            waiter_frame |= InFunction(w->stack[i], reinterpret_cast<const void*>(&StuckInWait));
        }
        CHECK(w->rsp != 0 && w->stack_words > 0, "no stack read for the waiter");
        CHECK(waiter_frame, "no return address into StuckInWait on the waiter's stack (%u words)", w->stack_words);
        CHECK(InFunction(sp->rip, reinterpret_cast<const void*>(&Spinning)), "spinner rip %#llx not in Spinning",
              static_cast<unsigned long long>(sp->rip));
        const std::string line = StallWatch::FormatThread(*w, &NameInTest);
        CHECK(line.find("\"stall_test_waiter\"") != std::string::npos && line.find("| [rsp+") != std::string::npos &&
                  line.find("test+") != std::string::npos,
              "line: %s", line.c_str());
        if (round == 0) {
            std::printf("  %s\n  %s\n", line.c_str(), StallWatch::FormatThread(*sp, &NameInTest).c_str());
        }
        // Resumed: the spinner keeps counting.
        const u64 before = g_spins.load();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        CHECK(g_spins.load() > before, "the spinner did not run after the sample");
    }

    // Beat / threshold: the default is 10 s unless JSTARS_STALL_DUMP_S says otherwise.
    StallWatch::Beat(42);
    CHECK(StallWatch::ThresholdSeconds() == (std::getenv("JSTARS_STALL_DUMP_S") ? StallWatch::ThresholdSeconds() : 10u),
          "threshold");

    g_stop.store(true);
    SetEvent(ev);
    waiter.join();
    spinner.join();
    CloseHandle(ev);
    return Check::Finish("stall_watch_test");
}
