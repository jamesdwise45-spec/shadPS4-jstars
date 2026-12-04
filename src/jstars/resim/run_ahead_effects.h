// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// run_ahead_effects.h -- what HLE functions ask while run-ahead (run_ahead.h) runs frames ahead of the real timeline.
// Light on purpose: included by the kernel file system and the trophy library. Every query is false and every call a
// no-op (one relaxed atomic load) unless JSTARS_RUNAHEAD engaged in an Enhanced offline session, so Base and every
// session without run-ahead take the stock paths unchanged.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>

namespace JStars::Resim::RunAhead {

/// True while a speculative frame runs: a frame ahead of the real timeline whose state the next load throws away.
/// Any thread may read it. (InResim() is also true then: no sound, no rumble; the present gate decides the picture.)
bool Speculative();

/// Host state a load cannot put back. Counted only while a speculative chain is open (from the save before the first
/// speculative frame to the load decision); the link then keeps the chain (commit) instead of loading back, so the
/// real frames never redo the call against an already changed host state.
enum class HostEffect : uint8_t {
    SeqFileRead = 0,  // read / readv: advances the host file position (pread is positioned and safe)
    FileWrite = 1,    // write / writev / pwrite: the bytes are on disk
    RelativeSeek = 2, // lseek SEEK_CUR / SEEK_END: depends on the host file position
    Count
};

namespace Detail {
extern std::atomic<bool> g_chain_open;
void NoteSlow(HostEffect e);
} // namespace Detail

inline void NoteHostEffect(HostEffect e) {
    if (Detail::g_chain_open.load(std::memory_order_relaxed)) [[unlikely]] {
        Detail::NoteSlow(e);
    }
}

/// Defers a side effect a speculative frame asked for (a trophy unlock) until the chain's fate is known: it runs if
/// the chain is kept (commit) and is dropped if the chain is loaded away (the real frame asks again if it gets there).
void HoldEffect(std::function<void()> run);

} // namespace JStars::Resim::RunAhead
