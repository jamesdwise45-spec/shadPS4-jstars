// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// host_effects.h -- host-visible side effects held back while a re-run frame executes (resim netplay). Pure and
// fmt-free (host-tested).
//
// A re-run frame replays a frame the player already saw; anything it does outside the guest (pad vibration, light
// bar) must not happen twice, and the value the re-run ends on is the one that should hold afterwards. So while
// JStars::Resim::InResim() is true, pad.cpp hands each such call to Put under a key (kind x handle): the newest
// request per key replaces older ones, nothing reaches the device. Flush (game_link, when the next first-run frame
// starts) runs the newest request of every key, once. Outside re-runs the calls go straight to the device as before.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>

namespace JStars::Net::HostEffects {

enum class Kind : uint8_t { Vibration = 1, LightBar = 2 };

inline uint64_t Key(Kind kind, int32_t handle) {
    return (uint64_t(kind) << 32) | uint32_t(handle);
}

class Deferred {
public:
    void Put(uint64_t key, std::function<void()> fn);
    // Runs the newest request of every key (outside the lock), in key order. Returns how many ran.
    size_t Flush();
    // Forgets every pending request without running it (run-ahead: the speculative frames that asked were loaded
    // away; the real frame asks again). Returns how many were dropped.
    size_t Discard();
    size_t Pending() const;
    uint64_t Held() const;    // requests taken by Put
    uint64_t Replaced() const; // ... that a newer request for the same key replaced (never ran)
    uint64_t Ran() const;     // requests run by Flush
    uint64_t Discarded() const; // requests dropped by Discard

private:
    mutable std::mutex m_;
    std::map<uint64_t, std::function<void()>> pending_;
    uint64_t held_ = 0, replaced_ = 0, ran_ = 0, discarded_ = 0;
};

Deferred& Global();

} // namespace JStars::Net::HostEffects
