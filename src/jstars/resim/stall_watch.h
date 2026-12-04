// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <vector>
#include "common/types.h"

// Stall watch for netplay resim and run-ahead (resim_link.cpp): the pad-read boundary beats every
// frame; when no beat arrives for JSTARS_STALL_DUMP_S seconds (default 10, 0 = off) a watchdog thread
// logs, once per stall, every thread of the process with its RIP and the guest / emulator return
// addresses found on its stack, plus a caller-supplied state line (parking slots, protection
// arbiter). For freezes that leave no log line (run 20261204-115906: frames stop, no thread spins).
// Windows only; elsewhere Start does nothing.
namespace JStars::Resim::StallWatch {

/// Extra state for the dump, called on the watchdog thread (read atomics / thread-safe getters only).
using ExtraFn = std::string (*)(void* ctx);

/// Starts the watchdog once (later calls only replace extra / ctx). The first beat arms it.
void Start(ExtraFn extra, void* ctx);

/// A frame boundary was reached (any thread, cheap).
void Beat(u64 boundary);

/// Seconds without a beat before a dump (JSTARS_STALL_DUMP_S); 0 = off.
u32 ThresholdSeconds();

/// Formats one thread line of a dump (exposed for the host test): name, tid, rip and the stack
/// return addresses, each through `name_of` (module+offset or hex).
struct ThreadSample {
    u32 tid = 0;
    std::string name;
    u64 rip = 0, rsp = 0;
    u64 stack[64] = {};
    u32 stack_words = 0;
};
using NameFn = std::string (*)(u64 addr, bool* known);
std::string FormatThread(const ThreadSample& t, NameFn name_of, u32 max_frames = 8);

/// Takes a sample of every other thread of this process (Windows; false elsewhere). Allocates
/// before suspending each thread and never while one is suspended.
bool SampleThreads(std::vector<ThreadSample>* out);

} // namespace JStars::Resim::StallWatch
