// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "spectator.h"

#include <algorithm>

#include "hash.h"

namespace JStars::Netcore {

namespace {
constexpr size_t kChainRing = 4096;
}

SpectatorSession::SpectatorSession(const SpectatorConfig& cfg, Transport& transport) : cfg_(cfg), tr_(transport) {
    cfg_.num_players = std::clamp(cfg_.num_players, 1, kMaxPlayers);
    cfg_.checksum_interval = std::max(1, cfg_.checksum_interval);
    cfg_.delay_frames = std::max(1, cfg_.delay_frames);
    tag_ = uint32_t(Mix64(cfg_.session_id ^ 0x5EED));
    manifest_hash_ = cfg_.manifest.Hash();
    for (auto& q : q_)
        q.Reset(kNoFrame);
    my_chain_.assign(kChainRing, {kNoFrame, 0});
    pkt_ = std::make_unique<Proto::Packet>();
}

SpectatorSession::~SpectatorSession() = default;

Frame SpectatorSession::ReceivedFrame() const {
    Frame m = kFrameMax;
    for (int p = 0; p < cfg_.num_players; ++p)
        m = std::min(m, q_[size_t(p)].Contiguous());
    return m;
}

void SpectatorSession::Poll(int64_t now_us) {
    int from = -1;
    for (int i = 0; i < 256; ++i) {
        const int n = tr_.Receive(from, rx_.data(), rx_.size());
        if (n < 0)
            break;
        if (from != cfg_.host_address)
            continue;
        if (Proto::Decode(std::span<const uint8_t>(rx_.data(), size_t(n)), *pkt_) != Proto::ParseError::Ok)
            continue;
        if (pkt_->header.session_tag != tag_)
            continue;
        if (pkt_->header.type == Proto::Type::Reject) {
            rejected_ = true;
            continue;
        }
        if (pkt_->header.type != Proto::Type::SpecFeed)
            continue;
        const Proto::SpecFeed& f = pkt_->feed;
        if (f.num_players != cfg_.num_players)
            continue;
        for (int k = 0; k < f.count; ++k)
            for (int p = 0; p < cfg_.num_players; ++p)
                q_[size_t(p)].Confirm(f.start + k, f.inputs[size_t(k)][size_t(p)]);
        // keep one host checkpoint every 16 frames (bounded queue)
        if (f.has_check && host_checks_.size() < 256 &&
            (host_checks_.empty() || f.check.frame >= host_checks_.back().frame + 16))
            host_checks_.push_back(f.check);
    }
    // compare the host's chain values against ours once we got that far
    for (size_t i = 0; i < host_checks_.size();) {
        const Proto::CheckPoint c = host_checks_[i];
        if (c.frame > chained_upto_) {
            ++i;
            continue;
        }
        const auto& mine = my_chain_[size_t(c.frame / cfg_.checksum_interval) % kChainRing];
        if (mine.first == c.frame && mine.second != c.chain && !desync_reported_) {
            desync_reported_ = true;
            Event e;
            e.kind = EventKind::Desync;
            e.frame = c.frame;
            e.exact = false; // spectators only see chain values: the frame is "at or before"
            e.local_value = mine.second;
            e.remote_value = c.chain;
            events_.push_back(e);
        }
        host_checks_.erase(host_checks_.begin() + std::ptrdiff_t(i));
    }
    if (now_us - last_ack_ >= cfg_.ack_interval_us) {
        last_ack_ = now_us;
        Proto::Header h;
        h.type = Proto::Type::SpecAck;
        h.session_tag = tag_;
        h.sender = uint8_t(0xF0 + cfg_.spectator_index);
        Proto::SpecAck a;
        a.manifest = manifest_hash_;
        a.ack = ReceivedFrame();
        const size_t n = Proto::EncodeSpecAck(h, a, buf_.data(), buf_.size());
        if (n)
            tr_.Send(cfg_.host_address, std::span<const uint8_t>(buf_.data(), n));
    }
}

void SpectatorSession::Emit(std::vector<Request>& out) {
    Request r;
    r.kind = RequestKind::Advance;
    r.frame = cur_;
    r.num_players = uint8_t(cfg_.num_players);
    for (int p = 0; p < cfg_.num_players; ++p)
        q_[size_t(p)].Get(cur_, r.inputs[size_t(p)]);
    out.push_back(r);
    if (cur_ % cfg_.checksum_interval == 0) {
        Request c;
        c.kind = RequestKind::Checksum;
        c.frame = cur_;
        c.num_players = r.num_players;
        out.push_back(c);
    }
    ++cur_;
}

SpectatorSession::Status SpectatorSession::AdvanceFrame(int64_t now_us, std::vector<Request>& out) {
    Poll(now_us);
    if (rejected_)
        return Status::Ended;
    const Frame have = ReceivedFrame();
    if (!started_) {
        if (have + 1 < cfg_.delay_frames)
            return Status::Waiting;
        started_ = true;
    }
    if (have < cur_)
        return Status::Waiting;
    Emit(out);
    if (have - cur_ > 2 * cfg_.delay_frames && have >= cur_)
        Emit(out);
    return Status::Advanced;
}

void SpectatorSession::SetChecksum(Frame f, uint64_t value) {
    if (f != chained_upto_ + 1 && !(chained_upto_ < f && f % cfg_.checksum_interval == 0))
        return;
    chain_ = ChainHash(chain_, f, value);
    chained_upto_ = f;
    my_chain_[size_t(f / cfg_.checksum_interval) % kChainRing] = {f, chain_};
}

bool SpectatorSession::PopEvent(Event& e) {
    if (events_.empty())
        return false;
    e = events_.front();
    events_.pop_front();
    return true;
}

} // namespace JStars::Netcore
