// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// toy_game.h -- deterministic stand-in for the fight: 8 bodies in a box with float physics (gravity, drag, wall bounces,
// pairwise circle collisions with sqrt), an in-state xorshift RNG that kicks bodies, and scores. Players 0..3 steer bodies
// 0..3 with the stick and kick with button bit 0. Save/load copy the POD state into slots. Optional fault injection:
// a hidden counter outside the state is mixed in at one frame (non-determinism the synctest must catch), or a fixed bias
// on one instance (a desync the session must report).
#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "jstars/netcore/hash.h"
#include "jstars/netcore/rng.h"
#include "jstars/netcore/types.h"

namespace ToyGame {

using namespace JStars::Netcore;

struct State {
    uint32_t frame;
    uint32_t rng;
    float px[8], py[8], vx[8], vy[8];
    int32_t score[4];
    int32_t hits;
};

class Game {
public:
    static constexpr int kBodies = 8;
    explicit Game(uint32_t seed = 12345) { Reset(seed); }
    void Reset(uint32_t seed) {
        std::memset(&s_, 0, sizeof(s_));
        s_.rng = seed | 1u;
        for (int i = 0; i < kBodies; ++i) {
            s_.px[i] = 10.0f + 10.0f * float(i);
            s_.py[i] = 20.0f + 5.0f * float(i % 3);
        }
    }
    void Advance(const InputFrame& in, int num_players) {
        State& s = s_;
        for (int p = 0; p < num_players && p < 4; ++p) {
            const Input8& i = in[size_t(p)];
            s.vx[p] += (float(i.lx) - 128.0f) * 0.0009f;
            s.vy[p] += (float(i.ly) - 128.0f) * 0.0009f;
            if (i.buttons & 1) {
                s.vx[p] *= 1.05f;
                s.vy[p] -= 0.08f;
            }
            if (i.buttons & 2)
                s.vx[p] *= 0.9f;
        }
        if (inject_frame_ >= 0 && int64_t(s.frame) == inject_frame_)
            s.px[0] += 0.001f * float(hidden_++);   // not part of the state: differs between first run and re-run
        if (bias_frame_ >= 0 && int64_t(s.frame) == bias_frame_)
            s.vy[5] += 0.0001f;                     // this instance alone: a desync
        if ((s.frame % 37) == 0) {
            const uint32_t r = NextRng();
            const int b = int(r % kBodies);
            s.vx[b] += float(int((r >> 8) % 200) - 100) * 0.002f;
            s.vy[b] += float(int((r >> 16) % 200) - 100) * 0.002f;
        }
        for (int i = 0; i < kBodies; ++i) {
            s.vy[i] += 0.01f;
            s.vx[i] *= 0.995f;
            s.vy[i] *= 0.995f;
            s.px[i] += s.vx[i];
            s.py[i] += s.vy[i];
            if (s.px[i] < 0) { s.px[i] = -s.px[i]; s.vx[i] = -s.vx[i] * 0.9f; }
            if (s.px[i] > 100) { s.px[i] = 200 - s.px[i]; s.vx[i] = -s.vx[i] * 0.9f; }
            if (s.py[i] < 0) { s.py[i] = -s.py[i]; s.vy[i] = -s.vy[i] * 0.9f; }
            if (s.py[i] > 60) { s.py[i] = 120 - s.py[i]; s.vy[i] = -s.vy[i] * 0.8f; }
        }
        for (int i = 0; i < kBodies; ++i)
            for (int j = i + 1; j < kBodies; ++j) {
                const float dx = s.px[j] - s.px[i], dy = s.py[j] - s.py[i];
                const float d2 = dx * dx + dy * dy;
                if (d2 < 16.0f && d2 > 1e-6f) {
                    const float d = std::sqrt(d2);
                    const float nx = dx / d, ny = dy / d;
                    const float rel = (s.vx[j] - s.vx[i]) * nx + (s.vy[j] - s.vy[i]) * ny;
                    if (rel < 0) {
                        s.vx[i] += rel * nx; s.vy[i] += rel * ny;
                        s.vx[j] -= rel * nx; s.vy[j] -= rel * ny;
                        ++s.hits;
                        if (i < 4) ++s.score[i];
                        if (j < 4) ++s.score[j];
                    }
                    const float push = (4.0f - d) * 0.5f;
                    s.px[i] -= nx * push; s.py[i] -= ny * push;
                    s.px[j] += nx * push; s.py[j] += ny * push;
                }
            }
        ++s.frame;
        ++advances_;
    }
    uint64_t Checksum() const { return HashBytes(&s_, sizeof(s_)); }
    // Regions: 0 = bodies, 1 = rng + frame, 2 = scores
    int Regions(uint64_t out[3]) const {
        out[0] = HashBytes(s_.px, sizeof(float) * 8 * 4);
        out[1] = HashBytes(&s_.frame, 8);
        out[2] = HashBytes(s_.score, sizeof(s_.score) + sizeof(s_.hits));
        return 3;
    }
    void Save(int slot) {
        if (slot >= int(slots_.size()))
            slots_.resize(size_t(slot) + 1);
        slots_[size_t(slot)] = s_;
        ++saves_;
    }
    void Load(int slot) {
        s_ = slots_[size_t(slot)];
        ++loads_;
    }
    const State& Get() const { return s_; }
    uint32_t Frame() const { return s_.frame; }
    void InjectNonDeterminism(int64_t frame) { inject_frame_ = frame; }
    void InjectBias(int64_t frame) { bias_frame_ = frame; }
    uint64_t saves_ = 0, loads_ = 0, advances_ = 0;

private:
    uint32_t NextRng() {
        uint32_t x = s_.rng;
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        s_.rng = x;
        return x;
    }
    State s_;
    std::vector<State> slots_;
    int64_t inject_frame_ = -1, bias_frame_ = -1;
    int hidden_ = 0;
};

// Runs a request list against a game; checksum answers go to `on_checksum(frame, value, regions, n)`.
template <typename OnChecksum>
inline void Execute(Game& g, const std::vector<Request>& reqs, OnChecksum&& on_checksum) {
    for (const Request& r : reqs) {
        switch (r.kind) {
        case RequestKind::Save: g.Save(r.slot); break;
        case RequestKind::Load: g.Load(r.slot); break;
        case RequestKind::Advance: g.Advance(r.inputs, r.num_players); break;
        case RequestKind::Checksum: {
            uint64_t reg[3];
            const int n = g.Regions(reg);
            on_checksum(r.frame, g.Checksum(), reg, n);
            break;
        }
        }
    }
}

// Pad-like input generator: stick held for a while then changed, a mashed button (1-2 frame taps), a held guard button.
class InputGen {
public:
    explicit InputGen(uint64_t seed) : rng_(seed) {}
    Input8 Next() {
        if (stick_left_-- <= 0) {
            stick_left_ = 8 + int(rng_.Below(50));
            const int dir = int(rng_.Below(9));
            static const uint8_t dx[9] = {128, 0, 255, 128, 128, 0, 255, 0, 255};
            static const uint8_t dy[9] = {128, 128, 128, 0, 255, 0, 0, 255, 255};
            cur_.lx = dx[dir];
            cur_.ly = dy[dir];
        }
        // mash phase: taps of 1-2 frames separated by 1-3 frames
        if (mash_left_ > 0) {
            --mash_left_;
            if (tap_left_ > 0) {
                --tap_left_;
                cur_.buttons |= 1;
            } else if (gap_left_ > 0) {
                --gap_left_;
                cur_.buttons &= uint16_t(~1u);
            } else {
                tap_left_ = int(rng_.Below(2));
                gap_left_ = 1 + int(rng_.Below(3));
                cur_.buttons |= 1;
            }
        } else {
            cur_.buttons &= uint16_t(~1u);
            if (rng_.Chance(0.02))
                mash_left_ = 10 + int(rng_.Below(30));
        }
        if (guard_left_ > 0) {
            if (--guard_left_ == 0)
                cur_.buttons &= uint16_t(~2u);
        } else if (rng_.Chance(0.01)) {
            guard_left_ = 10 + int(rng_.Below(40));
            cur_.buttons |= 2;
        }
        cur_.flags = kInputFlagConnected;
        return cur_;
    }

private:
    JStars::Netcore::Rng rng_;
    Input8 cur_{};
    int stick_left_ = 0, mash_left_ = 0, tap_left_ = 0, gap_left_ = 0, guard_left_ = 0;
};

} // namespace ToyGame
