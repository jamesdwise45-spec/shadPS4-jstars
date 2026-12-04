// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "sim_network.h"

#include <cstring>
#include <deque>
#include <limits>

namespace JStars::Netcore {

class SimNetwork::Ep final : public Transport {
public:
    Ep(SimNetwork* net, int id) : net_(net), id_(id) {}
    void Send(int to, std::span<const uint8_t> data) override { net_->Send(id_, to, data.data(), data.size()); }
    int Receive(int& from, uint8_t* buf, size_t cap) override {
        if (inbox.empty())
            return -1;
        Packet* p = inbox.front();
        inbox.pop_front();
        int n = -1;
        if (p->data.size() <= cap) {
            if (!p->data.empty())
                std::memcpy(buf, p->data.data(), p->data.size());
            n = int(p->data.size());
            from = p->from;
            last_due_ = p->due;
        }
        delete p;
        if (n < 0)
            return Receive(from, buf, cap); // truncated: dropped
        return n;
    }
    // Delivery time on the network's virtual clock (a skewed peer maps it to its own clock).
    int64_t LastArrivalUs() const override { return last_due_; }
    ~Ep() override {
        for (Packet* p : inbox)
            delete p;
    }
    std::deque<Packet*> inbox;

private:
    SimNetwork* net_;
    int id_;
    int64_t last_due_ = -1;
};

SimNetwork::SimNetwork(uint64_t seed)
    : rng_(seed), links_(size_t(kMaxEndpoints) * kMaxEndpoints), stats_(links_.size()), bad_(links_.size(), false),
      busy_until_(links_.size(), 0) {}

SimNetwork::~SimNetwork() {
    while (!flight_.empty()) {
        delete flight_.top();
        flight_.pop();
    }
}

int SimNetwork::AddEndpoint() {
    const int id = int(eps_.size());
    eps_.push_back(std::make_unique<Ep>(this, id));
    return id;
}

Transport& SimNetwork::Endpoint(int id) { return *eps_[size_t(id)]; }

void SimNetwork::SetLink(int from, int to, const LinkParams& p) { links_[Index(from, to)] = p; }

void SimNetwork::SetAllLinks(const LinkParams& p) {
    for (auto& l : links_)
        l = p;
}

LinkParams& SimNetwork::Link(int from, int to) { return links_[Index(from, to)]; }

const LinkStats& SimNetwork::Stats(int from, int to) const { return stats_[Index(from, to)]; }

LinkStats SimNetwork::Total() const {
    LinkStats t;
    for (const auto& s : stats_) {
        t.sent += s.sent;
        t.delivered += s.delivered;
        t.lost += s.lost;
        t.duplicated += s.duplicated;
        t.queue_drops += s.queue_drops;
        t.bytes += s.bytes;
    }
    return t;
}

void SimNetwork::Send(int from, int to, const uint8_t* p, size_t n) {
    if (to < 0 || to >= int(eps_.size()) || from < 0 || from >= int(eps_.size()))
        return;
    const size_t li = Index(from, to);
    const LinkParams& L = links_[li];
    LinkStats& st = stats_[li];
    ++st.sent;
    st.bytes += n;
    if (L.cut) {
        ++st.lost;
        return;
    }
    // Burst state machine (Gilbert-Elliott), then independent loss.
    if (bad_[li]) {
        if (rng_.Chance(L.burst_exit))
            bad_[li] = false;
    } else if (rng_.Chance(L.burst_enter)) {
        bad_[li] = true;
    }
    if ((bad_[li] && rng_.Chance(L.burst_loss)) || rng_.Chance(L.loss)) {
        ++st.lost;
        return;
    }
    // Bandwidth: serialisation queue.
    int64_t depart = now_;
    if (L.bandwidth_kbps > 0) {
        const int64_t tx_us = int64_t(double(n + 28) * 8.0 * 1000.0 / L.bandwidth_kbps); // + IP/UDP header
        int64_t& busy = busy_until_[li];
        if (busy < now_)
            busy = now_;
        const double queued_bytes = double(busy - now_) * L.bandwidth_kbps / 8000.0;
        if (queued_bytes > double(L.queue_bytes)) {
            ++st.queue_drops;
            return;
        }
        busy += tx_us;
        depart = busy;
    }
    auto delay_us = [&]() {
        double d = L.delay_ms + rng_.Real() * L.jitter_ms;
        if (rng_.Chance(L.reorder))
            d += L.reorder_ms;
        return int64_t(d * 1000.0);
    };
    Enqueue(from, to, p, n, depart + delay_us());
    if (rng_.Chance(L.dup)) {
        ++st.duplicated;
        Enqueue(from, to, p, n, depart + delay_us());
    }
}

void SimNetwork::Enqueue(int from, int to, const uint8_t* p, size_t n, int64_t due) {
    auto* pk = new Packet{due, seq_++, from, to, std::vector<uint8_t>(p, p + n)};
    flight_.push(pk);
}

void SimNetwork::SetNow(int64_t now_us) {
    now_ = now_us;
    while (!flight_.empty() && flight_.top()->due <= now_) {
        Packet* p = flight_.top();
        flight_.pop();
        ++stats_[Index(p->from, p->to)].delivered;
        static_cast<Ep*>(eps_[size_t(p->to)].get())->inbox.push_back(p);
    }
}

int64_t SimNetwork::NextDelivery() const {
    return flight_.empty() ? std::numeric_limits<int64_t>::max() : flight_.top()->due;
}

} // namespace JStars::Netcore
