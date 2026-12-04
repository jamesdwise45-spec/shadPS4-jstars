// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// sim_network.h -- deterministic simulated network for tests: N endpoints in one process, a virtual clock (microseconds),
// per-directed-link delay, jitter, random loss, Gilbert-Elliott burst loss, duplication, reordering (extra delay on a share
// of packets), a bandwidth cap with a bounded queue, and on/off cuts. Same seed + same sends = same deliveries.
#pragma once

#include <cstdint>
#include <memory>
#include <queue>
#include <vector>

#include "rng.h"
#include "transport.h"

namespace JStars::Netcore {

struct LinkParams {
    double delay_ms = 0;      // one-way base delay
    double jitter_ms = 0;     // + uniform [0, jitter]
    double loss = 0;          // independent loss probability
    double dup = 0;           // duplicate probability
    double reorder = 0;       // probability of an extra reorder_ms delay (overtaken by later packets)
    double reorder_ms = 0;
    double burst_enter = 0;   // per packet: good -> bad state
    double burst_exit = 0.25; // per packet: bad -> good state
    double burst_loss = 1.0;  // loss probability in the bad state
    double bandwidth_kbps = 0;// 0 = unlimited
    size_t queue_bytes = 64 * 1024;
    bool cut = false;         // drop everything (unplugged cable)
};

struct LinkStats {
    uint64_t sent = 0, delivered = 0, lost = 0, duplicated = 0, queue_drops = 0, bytes = 0;
};

class SimNetwork {
public:
    explicit SimNetwork(uint64_t seed);
    ~SimNetwork();
    int AddEndpoint();
    Transport& Endpoint(int id);
    void SetLink(int from, int to, const LinkParams& p);
    void SetAllLinks(const LinkParams& p);
    LinkParams& Link(int from, int to);
    // Advance the virtual clock; packets due by `now_us` become receivable.
    void SetNow(int64_t now_us);
    int64_t Now() const { return now_; }
    // Earliest pending delivery time, or INT64_MAX.
    int64_t NextDelivery() const;
    const LinkStats& Stats(int from, int to) const;
    LinkStats Total() const;

private:
    struct Packet {
        int64_t due;
        uint64_t seq;
        int from, to;
        std::vector<uint8_t> data;
    };
    struct Later {
        bool operator()(const Packet* a, const Packet* b) const {
            return a->due != b->due ? a->due > b->due : a->seq > b->seq;
        }
    };
    class Ep;
    void Send(int from, int to, const uint8_t* p, size_t n);
    void Enqueue(int from, int to, const uint8_t* p, size_t n, int64_t due);
    size_t Index(int from, int to) const { return size_t(from) * kMaxEndpoints + size_t(to); }

    static constexpr int kMaxEndpoints = 16;
    Rng rng_;
    int64_t now_ = 0;
    uint64_t seq_ = 0;
    std::vector<std::unique_ptr<Ep>> eps_;
    std::vector<LinkParams> links_;
    std::vector<LinkStats> stats_;
    std::vector<bool> bad_;
    std::vector<int64_t> busy_until_;
    std::priority_queue<Packet*, std::vector<Packet*>, Later> flight_;
};

} // namespace JStars::Netcore
