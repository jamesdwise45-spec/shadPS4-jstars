// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "replay.h"

#include <algorithm>
#include <cstdio>

#include "protocol.h"
#include "session.h"
#include "wire.h"

namespace JStars::Netcore {

namespace {
constexpr uint16_t kFileVersion = 1;
constexpr int kChunkFrames = 256;

// Growable writer on a vector (replays are not latency-critical).
struct VecWriter {
    std::vector<uint8_t>& v;
    void Put(const uint8_t* p, size_t n) { v.insert(v.end(), p, p + n); }
    template <typename Fn>
    void With(size_t cap, Fn fn) {
        std::vector<uint8_t> tmp(cap);
        Writer w(tmp.data(), tmp.size());
        fn(w);
        Put(tmp.data(), w.Size());
    }
};
} // namespace

ReplayWriter::ReplayWriter(const ReplayHeader& h) : h_(h) {
    h_.num_players = std::clamp(h_.num_players, 1, kMaxPlayers);
    h_.checksum_interval = std::max(1, h_.checksum_interval);
}

void ReplayWriter::AddFrame(Frame f, const InputFrame& in) {
    if (f == Frame(frames_.size()))
        frames_.push_back(in);
}

void ReplayWriter::AddChecksum(Frame f, uint64_t cs) {
    if (checks_.empty() || f > checks_.back().first)
        checks_.emplace_back(f, cs);
}

void ReplayWriter::Capture(const Session& s) {
    const Frame conf = s.ConfirmedFrame();
    for (Frame f = Frame(frames_.size()); f <= conf && f < s.CurrentFrame() + kMaxDelayLimit + 1; ++f) {
        InputFrame in{};
        bool ok = true;
        for (int p = 0; p < h_.num_players; ++p)
            ok &= s.ConfirmedInput(f, p, in[size_t(p)]);
        if (!ok)
            break;
        frames_.push_back(in);
    }
    std::vector<std::pair<Frame, uint64_t>> got;
    s.FinalizedChecksums(next_check_, got);
    for (const auto& c : got)
        AddChecksum(c.first, c.second);
    if (!checks_.empty())
        next_check_ = checks_.back().first + 1;
}

std::vector<uint8_t> ReplayWriter::Serialize() const {
    std::vector<uint8_t> out;
    VecWriter vw{out};
    vw.With(256 + h_.setup.size(), [&](Writer& w) {
        w.Bytes("JSNR", 4);
        w.U16(kFileVersion);
        w.U64(h_.manifest.Hash());
        w.U32(h_.manifest.game_version);
        w.U64(h_.manifest.build_id);
        w.U64(h_.manifest.region_list_hash);
        w.U64(h_.manifest.settings_hash);
        w.U8(uint8_t(h_.num_players));
        w.U16(uint16_t(h_.checksum_interval));
        w.VarU(uint32_t(h_.setup.size()));
        w.Bytes(h_.setup.data(), h_.setup.size());
    });
    for (size_t start = 0; start < frames_.size(); start += kChunkFrames) {
        const int count = int(std::min<size_t>(kChunkFrames, frames_.size() - start));
        std::vector<uint8_t> body(16 + size_t(count) * 10 * size_t(h_.num_players));
        Writer w(body.data(), body.size());
        w.VarU(uint32_t(start));
        w.U16(uint16_t(count));
        for (int p = 0; p < h_.num_players; ++p)
            Proto::EncodeInputsStrided(w, &frames_[start][size_t(p)], kMaxPlayers, count, body.size());
        vw.With(8, [&](Writer& hw) {
            hw.U8(1);
            hw.U32(uint32_t(w.Size()));
        });
        vw.Put(body.data(), w.Size());
    }
    for (size_t i = 0; i < checks_.size(); i += 1024) {
        const size_t n = std::min<size_t>(1024, checks_.size() - i);
        std::vector<uint8_t> body(8 + n * 16);
        Writer w(body.data(), body.size());
        w.VarU(uint32_t(n));
        Frame prev = i ? checks_[i - 1].first : 0;
        for (size_t k = 0; k < n; ++k) {
            w.VarU(uint32_t(checks_[i + k].first - prev));
            w.U64(checks_[i + k].second);
            prev = checks_[i + k].first;
        }
        vw.With(8, [&](Writer& hw) {
            hw.U8(2);
            hw.U32(uint32_t(w.Size()));
        });
        vw.Put(body.data(), w.Size());
    }
    vw.With(16, [&](Writer& w) {
        w.U8(0xFF);
        w.U32(5);
        w.U8(0);
        w.U32(uint32_t(frames_.size()));
    });
    // the end chunk payload is "u8 0 + u32 frames" (fixed size), not a varu, so it can be patched in place later
    return out;
}

bool ReplayWriter::WriteFile(const std::string& path) const {
    const auto bytes = Serialize();
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f)
        return false;
    const bool ok = std::fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
    return std::fclose(f) == 0 && ok;
}

bool ReplayReader::Parse(std::span<const uint8_t> data) {
    frames_.clear();
    checks_.clear();
    error_.clear();
    Reader r(data.data(), data.size());
    char magic[4] = {};
    r.Bytes(magic, 4);
    if (!r.Ok() || magic[0] != 'J' || magic[1] != 'S' || magic[2] != 'N' || magic[3] != 'R')
        return Fail("not a replay file");
    if (r.U16() != kFileVersion)
        return Fail("unsupported replay version");
    const uint64_t mh = r.U64();
    h_.manifest.game_version = r.U32();
    h_.manifest.build_id = r.U64();
    h_.manifest.region_list_hash = r.U64();
    h_.manifest.settings_hash = r.U64();
    h_.num_players = r.U8();
    h_.checksum_interval = r.U16();
    const uint32_t setup_len = r.VarU();
    if (!r.Ok() || setup_len > r.Remaining())
        return Fail("truncated header");
    h_.setup.resize(setup_len);
    r.Bytes(h_.setup.data(), setup_len);
    if (!r.Ok() || h_.num_players < 1 || h_.num_players > kMaxPlayers || h_.checksum_interval < 1)
        return Fail("bad header");
    if (h_.manifest.Hash() != mh)
        return Fail("manifest hash mismatch");
    bool ended = false;
    while (!r.AtEnd() && !ended) {
        const uint8_t tag = r.U8();
        const uint32_t len = r.U32();
        Reader c = r.Sub(len);
        if (!r.Ok())
            return Fail("truncated chunk");
        if (tag == 1) {
            const uint32_t start = c.VarU();
            const uint16_t count = c.U16();
            if (!c.Ok() || count == 0 || count > kChunkFrames || start != frames_.size() ||
                Frame(start) + count > kMaxFrames)
                return Fail("bad input chunk");
            frames_.resize(size_t(start) + count);
            for (int p = 0; p < h_.num_players; ++p)
                if (!Proto::DecodeInputs(c, &frames_[start][size_t(p)], kMaxPlayers, count))
                    return Fail("bad input coding");
        } else if (tag == 2) {
            const uint32_t n = c.VarU();
            if (!c.Ok() || n > 1024)
                return Fail("bad checksum chunk");
            Frame prev = checks_.empty() ? 0 : checks_.back().first;
            for (uint32_t k = 0; k < n; ++k) {
                const uint32_t d = c.VarU();
                const uint64_t v = c.U64();
                if (!c.Ok() || int64_t(prev) + d > kMaxFrames || (!checks_.empty() && d == 0))
                    return Fail("bad checksum entry");
                prev = Frame(prev + Frame(d));
                checks_.emplace_back(prev, v);
            }
        } else if (tag == 0xFF) {
            c.U8();
            const uint32_t total = c.U32();
            if (!c.Ok() || total != frames_.size())
                return Fail("frame count mismatch");
            ended = true;
        }
        // unknown chunks are skipped
    }
    if (!ended)
        return Fail("missing end chunk");
    return true;
}

bool ReplayReader::ReadFile(const std::string& path) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f)
        return Fail("cannot open file");
    std::vector<uint8_t> bytes;
    uint8_t buf[65536];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) {
        bytes.insert(bytes.end(), buf, buf + n);
        if (bytes.size() > (size_t(1) << 30)) {
            std::fclose(f);
            return Fail("file too large");
        }
    }
    std::fclose(f);
    return Parse(bytes);
}

bool ReplayReader::Checksum(Frame f, uint64_t& out) const {
    auto it = std::lower_bound(checks_.begin(), checks_.end(), std::make_pair(f, uint64_t(0)),
                               [](const auto& a, const auto& b) { return a.first < b.first; });
    if (it == checks_.end() || it->first != f)
        return false;
    out = it->second;
    return true;
}

void ReplayPlayer::Next(std::vector<Request>& out) {
    if (Done())
        return;
    Request a;
    a.kind = RequestKind::Advance;
    a.frame = cur_;
    a.num_players = uint8_t(r_.Header().num_players);
    a.inputs = r_.Inputs(cur_);
    out.push_back(a);
    uint64_t dummy;
    if (r_.Checksum(cur_, dummy)) {
        Request c;
        c.kind = RequestKind::Checksum;
        c.frame = cur_;
        c.num_players = a.num_players;
        out.push_back(c);
    }
    ++cur_;
}

void ReplayPlayer::SetChecksum(Frame f, uint64_t value) {
    uint64_t want;
    if (!r_.Checksum(f, want))
        return;
    ++compared_;
    if (want != value && first_mismatch_ == kNoFrame)
        first_mismatch_ = f;
}

} // namespace JStars::Netcore
