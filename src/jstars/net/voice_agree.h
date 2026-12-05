// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

// Voice-line end agreement (JSTARS_NETPLAY_DET_VOICE, on under netplay, off with =0).
//
// The game asks the CRI sound library for each sound player's status (criAtomExPlayer_GetStatus)
// and advances the fighter intros (and other voice-paced logic) when a line has ended. The end is
// set by the CRI threads from the real-time audio output, so the two PCs see it on different
// frames (soundlog: PLAYEND 1-2 frames apart) and the intros desync.
//
// Here a status change into a finished state (STOP 0, PLAYEND 3, ERROR 4) is kept from the game
// until both PCs have seen it: each PC publishes a one-byte running sum of the ends it has seen
// (order-free: sum of a hash of player and status) in the reserved `aux` byte of its input; on a
// frame whose inputs carry equal sums (identical inputs on both PCs, so the same frame on both),
// every end up to that sum becomes visible. Changes into an active state (PREP 1, PLAYING 2) pass
// at once (the game's own Play sets them synchronously).
//
// If the sums stay different for kTimeoutFrames frames (an end one PC never saw, e.g. a line the
// game stopped first), every pending end is released and both PCs restart their sums from the
// values in that frame's inputs (a deterministic decision; the visible state may then differ, the
// sync check reports it).
//
// Pure logic, no emulator types (host-tested in tests/voice_agree_test.cpp).
namespace JStars::Net::Voice {

class Agree {
public:
    static constexpr int64_t kTimeoutFrames = 120;

    /// The status to give the game for CRI player `id` whose real status is `real`. Main thread.
    uint32_t OnStatus(uint64_t id, uint32_t real);
    /// This PC's running sum (its input's aux byte).
    uint8_t LocalAux() const {
        return sum_;
    }
    /// Every frame, before the game runs it: the frame's inputs' aux bytes (index 0 = player 1) and
    /// this PC's player index. A frame number not above the previous one is a rewind (resim): ends
    /// released at or after it are hidden again and decided anew from the re-run's inputs.
    void OnFrame(int64_t frame, uint8_t aux0, uint8_t aux1, int me);
    /// A frame whose agreement inputs are not known (yet): rewind bookkeeping only, no decision.
    void OnFrameUnknown(int64_t frame);

    struct Stats {
        uint64_t ends_seen = 0, ends_released = 0, timeouts = 0, rewinds = 0, masked_reads = 0, cancelled = 0;
        uint64_t rewinds_unrestored = 0; // rewinds to a frame with no kept state (deeper than kKeepFrames)
        int64_t max_wait = 0; // frames between seeing an end and its release (max)
    };
    const Stats& GetStats() const {
        return stats_;
    }
    static bool Terminal(uint32_t s) {
        return s == 0 || s == 3 || s == 4;
    }
    static uint8_t Hash(uint64_t id, uint32_t status);

private:
    struct End {
        uint64_t id;
        uint32_t status;
        uint8_t sum_after;
        int64_t seen_frame;
        int64_t released = -1;
        bool cancelled = false; // taken back (active again before release)
        int64_t cancelled_frame = -1;
    };
    struct Track {
        bool seen_active = false;
        uint32_t active = 0; // last active status given to the game
        std::vector<size_t> ends; // this player's ends since it was last active (indices into ends_)
    };
    static constexpr int64_t kKeepFrames = 64; // deeper than any rewind
    // The state as it was when a frame began (before its decisions and the game's status reads).
    // A rewind (resim) puts it back: the re-run must see each player's status as the first run of
    // that frame did, not as later frames left it (a line the game started after the saved frame
    // would otherwise hide the end the game saw there, and the re-run takes another path).
    struct Kept {
        int64_t frame = -1;
        std::unordered_map<uint64_t, Track> track;
        size_t ends = 0;
        uint8_t sum = 0;
        int64_t mismatch_since = -1;
        uint8_t base_local = 0, base0 = 0, base1 = 0;
    };
    void BeginFrame(int64_t frame);
    void AdvanceOpen();
    std::vector<Kept> kept_ = std::vector<Kept>(size_t(kKeepFrames));
    size_t first_open_ = 0; // ends before this are released for good
    std::vector<End> ends_;
    std::unordered_map<uint64_t, Track> track_;
    uint8_t sum_ = 0;
    int64_t frame_ = -1;
    int64_t mismatch_since_ = -1;
    uint8_t base_local_ = 0, base0_ = 0, base1_ = 0;
    Stats stats_;
};

/// Switch: JSTARS_NETPLAY set (and not "0") and JSTARS_NETPLAY_DET_VOICE not "0".
bool ParseOn(const char* netplay, const char* det_voice);

// ---- emulator glue (voice_hook.cpp) ----
/// True when the switch is on (read once).
bool On();
/// Installs the hook on the game's criAtomExPlayer_GetStatus (once; main thread at a boundary).
void Install();
/// Per frame (main thread): forwards to the process-wide Agree.
void OnFrame(int64_t frame, uint8_t aux0, uint8_t aux1, int me);
void OnFrameUnknown(int64_t frame);
uint8_t LocalAux();
/// The process-wide agreement's totals (all zero until installed); the session trace logs their changes.
Agree::Stats GetStats();
/// One end-of-match log line.
void LogStats();

} // namespace JStars::Net::Voice
