// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// spectator.h -- a spectator: receives the confirmed input stream from one player PC and plays it back with a fixed
// buffer (delay_frames). No saves, no loads, no prediction: it only ever simulates confirmed frames. It checks its own
// checksums against the chain values the feeding PC sends and raises a Desync event on a mismatch.
#pragma once

#include <deque>
#include <memory>
#include <vector>

#include "input_queue.h"
#include "protocol.h"
#include "transport.h"
#include "types.h"

namespace JStars::Netcore {

struct SpectatorConfig {
    int host_address = -1;
    int spectator_index = 0;   // index in the feeding PC's spectator list
    int num_players = 2;
    uint64_t session_id = 0;
    Manifest manifest{};
    int delay_frames = 30;     // buffer before playback starts (1 s)
    int checksum_interval = 1;
    int ack_interval_us = 50'000;
};

class SpectatorSession {
public:
    enum class Status : uint8_t { Advanced, Waiting, Ended };
    SpectatorSession(const SpectatorConfig& cfg, Transport& transport);
    ~SpectatorSession();
    void Poll(int64_t now_us);
    // Emits Advance (+ Checksum) for the next frame when its inputs are in and the buffer is filled. When the buffer holds
    // more than 2 x delay_frames it emits two frames to catch up.
    Status AdvanceFrame(int64_t now_us, std::vector<Request>& out);
    void SetChecksum(Frame f, uint64_t value);
    bool PopEvent(Event& e);
    Frame CurrentFrame() const { return cur_; }
    Frame ReceivedFrame() const;
    bool Rejected() const { return rejected_; }

private:
    void Emit(std::vector<Request>& out);
    SpectatorConfig cfg_;
    Transport& tr_;
    uint32_t tag_ = 0;
    uint64_t manifest_hash_ = 0;
    std::array<InputQueue, kMaxPlayers> q_;
    Frame cur_ = 0;
    bool started_ = false, rejected_ = false;
    int64_t last_ack_ = INT64_MIN / 2;
    uint64_t chain_ = 0;
    Frame chained_upto_ = kNoFrame;
    std::vector<std::pair<Frame, uint64_t>> my_chain_;      // (frame, chain) ring
    std::vector<Proto::CheckPoint> host_checks_;
    bool desync_reported_ = false;
    std::deque<Event> events_;
    std::unique_ptr<Proto::Packet> pkt_;
    std::array<uint8_t, 2048> rx_{};
    std::array<uint8_t, Proto::kMaxPacket> buf_{};
};

} // namespace JStars::Netcore
