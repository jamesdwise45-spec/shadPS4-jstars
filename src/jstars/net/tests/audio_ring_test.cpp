// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// audio_ring_test.cpp -- the host ring of frame-paced audio (audio_ring.h) in simulated time: the guest pushes one
// frame's budget in a burst 30 times a second, the host pops one buffer per device period. Steady state without
// underruns or overflows; the netplay rate factor (game at 98 %) followed without underruns; a small clock mismatch
// absorbed by the fill control; a large one runs dry with fades instead of clicks; overflow drops back to the
// target; a join (cut in the guest's audio) is smoothed; sample conversion and the WAV dump.

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "jstars/net/audio_ring.h"
#include "jstars/netcore/tests/check.h"

using namespace JStars::Net::AudioRing;

namespace {

struct SimResult {
    Ring::Stats st;
    uint32_t min_fill_after_prime = UINT32_MAX;
    uint32_t max_fill = 0;
    float max_jump = 0.0f; // largest change between two consecutive output samples (channel 0)
    double last_step = 0.0;
};

// `seconds` of simulated time. Guest: `guest_hz` frames per second, each pushing floor-accumulated
// 48000 x speed / guest_hz frames of a 220 Hz sine (phase continuous). Host: 256-frame pops at 48 kHz device time
// with playback rate `rate`.
SimResult Simulate(double seconds, double speed, double rate, double guest_hz = 30.0) {
    Ring ring(2, 2400, 12800);
    SimResult r;
    const double dt = 1e-5; // 10 us steps
    double next_frame = 0.0, next_pop = 0.0, acc = 0.0, phase = 0.0;
    std::vector<float> in, out(256 * 2);
    float prev = 0.0f;
    bool primed = false;
    for (double t = 0.0; t < seconds; t += dt) {
        if (t >= next_frame) {
            next_frame += 1.0 / guest_hz;
            acc += 48000.0 * speed / guest_hz;
            const uint32_t n = uint32_t(acc);
            acc -= n;
            in.resize(size_t(n) * 2);
            for (uint32_t i = 0; i < n; ++i) {
                const float v = 0.5f * float(std::sin(phase));
                phase += 2.0 * 3.14159265358979 * 220.0 / 48000.0;
                in[i * 2] = v;
                in[i * 2 + 1] = v;
            }
            ring.PushFloat(in.data(), n);
            r.max_fill = std::max(r.max_fill, ring.Fill());
        }
        if (t >= next_pop) {
            next_pop += 256.0 / 48000.0;
            ring.Pop(out.data(), 256, rate);
            if (!ring.Starved()) {
                primed = true;
            }
            if (primed) {
                r.min_fill_after_prime = std::min(r.min_fill_after_prime, ring.Fill());
            }
            for (uint32_t i = 0; i < 256; ++i) {
                r.max_jump = std::max(r.max_jump, std::fabs(out[i * 2] - prev));
                prev = out[i * 2];
            }
        }
    }
    r.st = ring.GetStats();
    r.last_step = ring.Step(rate);
    return r;
}

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    const std::string work = argc > 1 && argv[argc - 1][0] != '-' ? argv[argc - 1] : ".";

    // A 220 Hz sine at amplitude 0.5 changes by at most 2*pi*220/48000*0.5 = 0.0144 per sample.
    const float kSmooth = 0.03f;

    // ---- steady state: 30 bursts of ~1600 frames per second against 48 kHz pops
    {
        const SimResult r = Simulate(60.0, 1.0, 1.0);
        CHECK(r.st.underruns == 0, "steady: no underruns (%llu)", (unsigned long long)r.st.underruns);
        CHECK(r.st.overflows == 0, "steady: no overflows (%llu)", (unsigned long long)r.st.overflows);
        CHECK(r.max_jump < kSmooth, "steady: no clicks (max jump %.4f)", r.max_jump);
        CHECK(r.min_fill_after_prime > 0 && r.max_fill < 12800, "fill bounded (%u .. %u)", r.min_fill_after_prime,
              r.max_fill);
        CHECK(std::fabs(r.last_step - 1.0) < 0.01, "step near 1 (%.5f)", r.last_step);
        std::printf("RESULT audio_ring_steady_fill %u..%u\n", r.min_fill_after_prime, r.max_fill);
    }
    // ---- netplay rate factor: the game runs at 98 % and the host follows (SetPlaybackRate 0.98)
    {
        const SimResult r = Simulate(60.0, 0.98, 0.98);
        CHECK(r.st.underruns == 0 && r.st.overflows == 0, "rate 0.98 followed: %llu underruns, %llu overflows",
              (unsigned long long)r.st.underruns, (unsigned long long)r.st.overflows);
        const SimResult f = Simulate(60.0, 1.02, 1.02);
        CHECK(f.st.underruns == 0 && f.st.overflows == 0, "rate 1.02 followed: %llu underruns, %llu overflows",
              (unsigned long long)f.st.underruns, (unsigned long long)f.st.overflows);
    }
    // ---- a 1 % clock mismatch without a rate factor: absorbed by the fill control
    {
        const SimResult r = Simulate(120.0, 0.99, 1.0);
        CHECK(r.st.underruns == 0, "1 %% slow guest: no underruns (%llu)", (unsigned long long)r.st.underruns);
        const SimResult f = Simulate(120.0, 1.01, 1.0);
        CHECK(f.st.overflows == 0, "1 %% fast guest: no overflows (%llu)", (unsigned long long)f.st.overflows);
        CHECK(r.max_jump < kSmooth && f.max_jump < kSmooth, "no clicks (%.4f, %.4f)", r.max_jump, f.max_jump);
    }
    // ---- 10 % slow guest (a stalling game): runs dry, with fades, never clicks
    {
        const SimResult r = Simulate(30.0, 0.90, 1.0);
        CHECK(r.st.underruns > 0, "10 %% slow guest runs dry (%llu underruns)", (unsigned long long)r.st.underruns);
        CHECK(r.st.silent > 0, "silence played (%llu frames)", (unsigned long long)r.st.silent);
        CHECK(r.max_jump < 0.05f, "underruns fade out / in (max jump %.4f)", r.max_jump);
        // 10 % fast: overflows, bounded latency
        const SimResult f = Simulate(30.0, 1.10, 1.0);
        CHECK(f.st.overflows > 0 && f.max_fill <= 12800, "10 %% fast guest drops (%llu overflows, max fill %u)",
              (unsigned long long)f.st.overflows, f.max_fill);
    }
    // ---- underrun fade on a DC signal: monotonic fade, then silence; resume only at the target with a fade in
    {
        Ring ring(1, 512, 2048);
        std::vector<float> dc(600, 0.5f), out(256);
        ring.PushFloat(dc.data(), 600);
        ring.Pop(out.data(), 256, 1.0);
        CHECK(out[0] < 0.05f && std::fabs(out[255] - 0.5f) < 1e-6f, "fade in after priming (%.3f .. %.3f)", out[0],
              out[255]);
        ring.Pop(out.data(), 256, 1.0); // ~88 left
        std::vector<float> last(256);
        ring.Pop(last.data(), 256, 1.0); // runs dry
        bool mono = true;
        int first_zero = -1;
        for (int i = 1; i < 256; ++i) {
            mono = mono && last[i] <= last[i - 1] + 1e-6f;
            if (first_zero < 0 && last[i] == 0.0f) {
                first_zero = i;
            }
        }
        CHECK(mono && first_zero > 0, "monotonic fade to silence (zero from %d)", first_zero);
        float maxd = 0;
        for (int i = 1; i < 256; ++i) {
            maxd = std::max(maxd, std::fabs(last[i] - last[i - 1]));
        }
        CHECK(maxd < 0.01f, "no step in the fade (%.4f)", maxd);
        CHECK(ring.GetStats().underruns == 1 && ring.Starved(), "one underrun, starved");
        ring.PushFloat(dc.data(), 300); // below the target: still silent
        ring.Pop(out.data(), 256, 1.0);
        CHECK(out[100] == 0.0f && ring.Fill() == 300, "waits for the target fill");
    }
    // ---- overflow: back to the target
    {
        Ring ring(2, 1000, 4000);
        std::vector<float> chunk(1600 * 2, 0.25f);
        for (int i = 0; i < 3; ++i) {
            ring.PushFloat(chunk.data(), 1600);
        }
        CHECK(ring.GetStats().overflows == 1, "third burst overflows (%llu)",
              (unsigned long long)ring.GetStats().overflows);
        CHECK(ring.Fill() == 1600, "fill after the drop: max(target, burst) (%u)", ring.Fill());
        CHECK(ring.GetStats().dropped == 3200 - 0, "dropped the old frames (%llu)",
              (unsigned long long)ring.GetStats().dropped);
    }
    // ---- join: +0.5 then a cut to -0.5: faded through zero, no click
    {
        Ring ring(1, 256, 4096);
        std::vector<float> a(1024, 0.5f), b(1024, -0.5f), out(2048);
        ring.PushFloat(a.data(), 1024);
        ring.Join();
        ring.PushFloat(b.data(), 1024);
        ring.Pop(out.data(), 2040, 1.0);
        float maxd = 0;
        for (int i = 100; i < 2040; ++i) {
            maxd = std::max(maxd, std::fabs(out[i] - out[i - 1]));
        }
        CHECK(maxd < 0.02f, "join smoothed (max jump %.4f)", maxd);
        CHECK(ring.GetStats().joins == 1, "join counted");
    }
    // ---- conversion and the WAV dump
    {
        const int16_t s[4] = {0, 16384, -32768, 32767};
        float f[4];
        S16ToFloat(s, f, 4);
        int16_t back[4];
        FloatToS16(f, back, 4);
        CHECK(f[1] == 0.5f && f[2] == -1.0f, "s16 -> float");
        CHECK(back[0] == 0 && std::abs(back[1] - 16384) <= 1 && back[2] == -32767 && std::abs(back[3] - 32767) <= 1,
              "round trip");
        const std::string path = work + "/dump_test.wav";
        {
            WavWriter w;
            CHECK(w.Open(path, 2, 48000), "wav open %s", path.c_str());
            std::vector<float> d(480 * 2, 0.25f);
            w.Write(d.data(), 480);
            w.Write(d.data(), 480);
            CHECK(w.Frames() == 960, "frames");
        }
        std::FILE* f2 = std::fopen(path.c_str(), "rb");
        CHECK(f2 != nullptr, "wav written");
        if (f2 != nullptr) {
            unsigned char h[44];
            const size_t n = std::fread(h, 1, 44, f2);
            std::fseek(f2, 0, SEEK_END);
            const long size = std::ftell(f2);
            std::fclose(f2);
            const uint32_t data = uint32_t(h[40]) | uint32_t(h[41]) << 8 | uint32_t(h[42]) << 16 |
                                  uint32_t(h[43]) << 24;
            CHECK(n == 44 && std::string(reinterpret_cast<char*>(h), 4) == "RIFF", "RIFF header");
            CHECK(data == 960 * 4 && size == 44 + 960 * 4, "data size patched (%u, file %ld)", data, size);
            std::remove(path.c_str());
        }
    }
    return Check::Finish("audio_ring_test");
}
