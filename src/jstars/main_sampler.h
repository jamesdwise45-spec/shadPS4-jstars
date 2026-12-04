// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

// Developer profiler, off by default: with JSTARS_PROFILE_MAIN=1 a host thread samples the game's
// main thread every millisecond (suspend, read RIP, resume) and logs the hottest places every
// 1800 frames: a guest address as module+offset, emulator code as "emulator+offset" with the
// nearest guest return address found on the stack.
namespace JStars::MainSampler {

/// The frame clock found the main thread (OS thread id).
void OnMainThread(u64 os_tid);
/// Called at every frame boundary with the frame number.
void OnFrame(u64 frame);

} // namespace JStars::MainSampler
