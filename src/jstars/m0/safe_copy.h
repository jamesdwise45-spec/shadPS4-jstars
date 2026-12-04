// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>

// Host-view copies of guest memory that survive a page being unmapped between the readability check
// and the copy (a loader thread freeing fight 1 while the main thread walks a pointer chain).
namespace JStars::M0 {

/// memcpy that returns false (and zero-fills dst) instead of crashing when the source faults. Write
/// tracking faults are still handled by the emulator first, exactly as for a game read.
/// Which side of an unmap race a read lands on is decided by timing, not by guest bytes; checksums
/// are only compared in fights, after loads, when no loader thread changes mappings.
bool SafeCopy(void* dst, const void* src, size_t n);

/// Host-view WRITE into guest memory: memcpy that returns false instead of crashing when the
/// destination faults, and never zero-fills (dst is the guest page: zeroing it would be a second
/// write into the page that just faulted). The bytes written before the fault stay written.
bool SafeWrite(void* dst, const void* src, size_t n);

/// True while SafeCopy runs on this thread: the Windows exception handler leaves an access
/// violation to SafeCopy's own handler instead of reporting it as unhandled (core/signals.cpp).
bool SafeCopyActive() noexcept;

} // namespace JStars::M0
