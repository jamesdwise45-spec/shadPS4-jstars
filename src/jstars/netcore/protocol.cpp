// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "protocol.h"

#include <algorithm>

#include "hash.h"

namespace JStars::Netcore {

uint64_t Manifest::Hash() const {
    uint64_t h = Mix64(0x4A53'4E43'4F52'4531ULL ^ game_version);
    h = HashCombine(h, build_id);
    h = HashCombine(h, region_list_hash);
    h = HashCombine(h, settings_hash);
    return h;
}

const char* ToString(EventKind k) {
    switch (k) {
    case EventKind::Synchronized: return "synchronized";
    case EventKind::PeerInterrupted: return "peer interrupted";
    case EventKind::PeerResumed: return "peer resumed";
    case EventKind::PlayerLeft: return "player left";
    case EventKind::SessionEnded: return "session ended";
    case EventKind::DelayChanged: return "input delay changed";
    case EventKind::Desync: return "desync";
    case EventKind::SyncTestMismatch: return "synctest mismatch";
    }
    return "?";
}

const char* ToString(EndReason r) {
    switch (r) {
    case EndReason::None: return "none";
    case EndReason::VersionMismatch: return "the other PC runs a different netplay version";
    case EndReason::ManifestMismatch: return "the other PC has a different game version, build or match settings";
    case EndReason::ConfigMismatch: return "the PCs disagree on the match setup";
    case EndReason::DeterminismMismatch: return "the other PC computes floating-point maths differently";
    case EndReason::HandshakeTimeout: return "the other PC did not answer";
    case EndReason::AllPeersLeft: return "every other player left";
    case EndReason::LocalLeave: return "you left the match";
    case EndReason::Internal: return "internal netplay error";
    }
    return "?";
}

namespace Proto {

const char* ToString(ParseError e) {
    switch (e) {
    case ParseError::Ok: return "ok";
    case ParseError::TooShort: return "too short";
    case ParseError::BadMagic: return "bad magic";
    case ParseError::BadVersion: return "bad version";
    case ParseError::BadType: return "bad type";
    case ParseError::Truncated: return "truncated";
    case ParseError::BadValue: return "bad value";
    case ParseError::TooMany: return "too many items";
    }
    return "?";
}

namespace {

constexpr Frame kMaxWireFrame = kFrameMax;

void PutHeader(Writer& w, const Header& h) {
    w.U16(kMagic);
    w.U8(h.version);
    w.U8(uint8_t(h.type));
    w.U32(h.session_tag);
    w.U8(h.sender);
}

bool ValidFrame(Frame f) { return f >= 0 && f <= kMaxWireFrame; }
bool ValidFrameOrNone(Frame f) { return f >= kNoFrame && f <= kMaxWireFrame; }

// Section helper: tag, u16 length (back-patched), payload.
struct SectionScope {
    Writer& w;
    size_t len_at;
    size_t start;
    SectionScope(Writer& w_, Section tag) : w(w_) {
        w.U8(uint8_t(tag));
        len_at = w.Size();
        w.U16(0);
        start = w.Size();
    }
    ~SectionScope() { w.PatchU16(len_at, uint16_t(w.Size() - start)); }
};

} // namespace

int EncodeInputsStrided(Writer& w, const Input8* in, size_t stride, int count, size_t max_bytes) {
    const size_t begin = w.Size();
    Input8 prev = Input8::Neutral();
    int i = 0;
    while (i < count) {
        const size_t before = w.Size();
        const Input8& cur = in[size_t(i) * stride];
        int used = 0;
        if (cur == prev) {
            int run = 1;
            while (i + run < count && run < 128 && in[size_t(i + run) * stride] == prev)
                ++run;
            w.U8(uint8_t(run - 1));
            used = run;
        } else {
            uint8_t a[8], b[8];
            cur.ToBytes(a);
            prev.ToBytes(b);
            uint8_t mask = 0;
            for (int k = 0; k < 8; ++k)
                if (a[k] != b[k])
                    mask |= uint8_t(1u << k);
            w.U8(0x80);
            w.U8(mask);
            for (int k = 0; k < 8; ++k)
                if (mask & (1u << k))
                    w.U8(a[k]);
            used = 1;
            prev = cur;
        }
        if (!w.Ok() || w.Size() - begin > max_bytes) {
            w.Rewind(before);
            break;
        }
        i += used;
    }
    return i;
}

int EncodeInputs(Writer& w, const Input8* in, int count, size_t max_bytes) {
    return EncodeInputsStrided(w, in, 1, count, max_bytes);
}

bool DecodeInputs(Reader& r, Input8* out, size_t stride, int count) {
    Input8 prev = Input8::Neutral();
    int i = 0;
    while (i < count) {
        const uint8_t tok = r.U8();
        if (!r.Ok())
            return false;
        if (tok < 0x80) {
            const int run = tok + 1;
            if (run > count - i)
                return false;
            for (int k = 0; k < run; ++k)
                out[size_t(i + k) * stride] = prev;
            i += run;
        } else if (tok == 0x80) {
            const uint8_t mask = r.U8();
            uint8_t b[8];
            prev.ToBytes(b);
            for (int k = 0; k < 8; ++k)
                if (mask & (1u << k))
                    b[k] = r.U8();
            if (!r.Ok() || mask == 0)
                return false;
            prev = Input8::FromBytes(b);
            out[size_t(i) * stride] = prev;
            ++i;
        } else {
            return false;
        }
    }
    return true;
}

size_t EncodeHello(const Header& h, const Hello& m, uint8_t* buf, size_t cap) {
    Writer w(buf, cap);
    PutHeader(w, h);
    w.U64(m.manifest);
    w.U64(m.float_digest);
    w.U32(m.mxcsr);
    w.U64(m.config_hash);
    w.U64(m.nonce);
    w.U8(m.have_yours);
    w.U32(m.ts);
    return w.Ok() ? w.Size() : 0;
}

size_t EncodeReject(const Header& h, const Reject& m, uint8_t* buf, size_t cap) {
    Writer w(buf, cap);
    PutHeader(w, h);
    w.U8(uint8_t(m.reason));
    w.U8(m.version);
    w.U64(m.manifest);
    w.U64(m.float_digest);
    w.U32(m.mxcsr);
    return w.Ok() ? w.Size() : 0;
}

static void PutGameTail(Writer& w, const Game& m);

size_t EncodeGame(const Header& h, const Game& m, uint8_t* buf, size_t cap) {
    Writer w(buf, cap);
    PutHeader(w, h);
    w.U32(m.ts);
    w.U32(m.echo_ts);
    w.U16(m.echo_hold);
    w.U8(m.flags);
    w.VarS(m.frame);
    w.U8(m.phase);
    w.U16(uint16_t(m.adv));
    w.U8(m.num_acks);
    for (int i = 0; i < m.num_acks && i < kMaxPlayers; ++i)
        w.VarS(m.frame - m.acks[size_t(i)]);
    // Everything after the input blocks must still fit: measure it first, then give the blocks only what is left
    // (a block that does not fit is cut or dropped; the next packet carries the rest).
    size_t tail = 0;
    {
        uint8_t scratch[kMaxPacket];
        Writer t(scratch, sizeof scratch);
        PutGameTail(t, m);
        tail = t.Ok() ? t.Size() : cap;
    }
    constexpr size_t kBlockOverhead = 10; // tag, length, player, start (varint, <= 5), count
    for (int b = 0; b < m.num_blocks && b < kMaxBlocks; ++b) {
        const InputBlock& blk = m.blocks[size_t(b)];
        if (blk.count == 0)
            continue;
        const size_t used = w.Size() + tail + kBlockOverhead;
        if (!w.Ok() || used >= cap)
            break;
        const size_t budget = std::min(kBlockByteBudget, cap - used);
        const size_t mark = w.Size();
        w.U8(uint8_t(Section::Inputs));
        const size_t len_at = w.Size();
        w.U16(0);
        const size_t start = w.Size();
        w.U8(blk.player);
        w.VarS(blk.start);
        const size_t count_at = w.Size();
        w.U8(blk.count);
        const int n = EncodeInputs(w, blk.inputs.data(), blk.count, budget);
        if (n <= 0 || !w.Ok()) {
            w.Rewind(mark); // drop this block; the next packet carries it
            continue;
        }
        if (n != blk.count)
            const_cast<uint8_t*>(w.Data())[count_at] = uint8_t(n);
        w.PatchU16(len_at, uint16_t(w.Size() - start));
    }
    PutGameTail(w, m);
    return w.Ok() ? w.Size() : 0;
}

// The Game sections after the input blocks.
static void PutGameTail(Writer& w, const Game& m) {
    for (int i = 0; i < m.num_checks && i < kMaxChecks; ++i) {
        SectionScope s(w, Section::Check);
        w.VarS(m.checks[size_t(i)].frame);
        w.U64(m.checks[size_t(i)].chain);
    }
    for (int i = 0; i < m.num_queries && i < kMaxQueries; ++i) {
        SectionScope s(w, Section::Query);
        w.VarS(m.queries[size_t(i)]);
    }
    for (int i = 0; i < m.num_answers && i < kMaxAnswers; ++i) {
        const Answer& a = m.answers[size_t(i)];
        SectionScope s(w, Section::Answer);
        w.VarS(a.frame);
        w.U8(a.missing);
        w.U64(a.checksum);
        w.U64(a.chain);
        const uint8_t nr = a.num_regions > kMaxRegions ? uint8_t(kMaxRegions) : a.num_regions;
        w.U8(nr);
        for (int k = 0; k < nr; ++k)
            w.U64(a.regions[size_t(k)]);
    }
    if (m.has_delay) {
        SectionScope s(w, Section::Delay);
        w.U8(m.delay.seq);
        w.VarS(m.delay.frame);
        w.U8(m.delay.delay);
    }
    if (m.has_stats) {
        SectionScope s(w, Section::Stats);
        w.U16(m.stat_rtt_p90_ms);
        w.U8(m.stat_depth_x16);
    }
    for (int i = 0; i < m.num_votes && i < kMaxPlayers; ++i) {
        SectionScope s(w, Section::Vote);
        w.U8(m.votes[size_t(i)].player);
        w.VarS(m.votes[size_t(i)].last);
    }
    for (int i = 0; i < m.num_leaves && i < kMaxPlayers; ++i) {
        SectionScope s(w, Section::Leave);
        w.U8(m.leaves[size_t(i)].player);
        w.VarS(m.leaves[size_t(i)].frame);
    }
    if (m.bye) {
        SectionScope s(w, Section::Bye);
        w.VarS(m.bye_frame);
    }
}

size_t EncodeSpecFeed(const Header& h, const SpecFeed& m, uint8_t* buf, size_t cap) {
    Writer w(buf, cap);
    PutHeader(w, h);
    w.VarS(m.start);
    const size_t count_at = w.Size();
    w.U8(m.count);
    w.U8(m.num_players);
    const uint8_t np = m.num_players > kMaxPlayers ? uint8_t(kMaxPlayers) : m.num_players;
    int n = m.count;
    // Every player column must hold the same frame count; shrink until all fit.
    for (;;) {
        const size_t mark = w.Size();
        bool fit = true;
        for (int p = 0; p < np; ++p) {
            const int got = EncodeInputsStrided(w, &m.inputs[0][size_t(p)], kMaxPlayers, n, 260);
            if (got != n) {
                fit = false;
                n = got > 0 ? got : 0;
                break;
            }
        }
        if (fit || n == 0) {
            if (!fit)
                w.Rewind(mark);
            break;
        }
        w.Rewind(mark);
    }
    if (w.Ok())
        const_cast<uint8_t*>(w.Data())[count_at] = uint8_t(n);
    w.U8(uint8_t((m.has_check ? 1 : 0) | (m.ended ? 2 : 0)));
    if (m.has_check) {
        w.VarS(m.check.frame);
        w.U64(m.check.chain);
    }
    if (m.ended)
        w.VarS(m.end_frame);
    return w.Ok() ? w.Size() : 0;
}

size_t EncodeSpecAck(const Header& h, const SpecAck& m, uint8_t* buf, size_t cap) {
    Writer w(buf, cap);
    PutHeader(w, h);
    w.U64(m.manifest);
    w.VarS(m.ack);
    return w.Ok() ? w.Size() : 0;
}

namespace {

ParseError DecodeGame(Reader& r, Game& g) {
    g.Clear();
    g.ts = r.U32();
    g.echo_ts = r.U32();
    g.echo_hold = r.U16();
    g.flags = r.U8();
    g.frame = r.VarS();
    g.phase = r.U8();
    g.adv = int16_t(r.U16());
    g.num_acks = r.U8();
    if (!r.Ok())
        return ParseError::Truncated;
    if (!ValidFrame(g.frame))
        return ParseError::BadValue;
    if (g.num_acks > kMaxPlayers)
        return ParseError::TooMany;
    for (int i = 0; i < g.num_acks; ++i) {
        const int32_t d = r.VarS();
        const int64_t ack = int64_t(g.frame) - d;
        if (!r.Ok())
            return ParseError::Truncated;
        if (ack < kNoFrame || ack > kMaxWireFrame)
            return ParseError::BadValue;
        g.acks[size_t(i)] = Frame(ack);
    }
    while (!r.AtEnd()) {
        const uint8_t tag = r.U8();
        const uint16_t len = r.U16();
        Reader s = r.Sub(len);
        if (!r.Ok())
            return ParseError::Truncated;
        switch (Section(tag)) {
        case Section::Inputs: {
            if (g.num_blocks >= kMaxBlocks)
                return ParseError::TooMany;
            InputBlock& b = g.blocks[g.num_blocks];
            b.player = s.U8();
            b.start = s.VarS();
            b.count = s.U8();
            if (!s.Ok())
                return ParseError::Truncated;
            if (b.player >= kMaxPlayers || !ValidFrame(b.start) || b.count == 0 || b.count > kMaxBlockFrames ||
                b.start > kMaxWireFrame - kMaxBlockFrames)
                return ParseError::BadValue;
            if (!DecodeInputs(s, b.inputs.data(), 1, b.count))
                return ParseError::BadValue;
            ++g.num_blocks;
            break;
        }
        case Section::Check: {
            if (g.num_checks >= kMaxChecks)
                return ParseError::TooMany;
            CheckPoint& c = g.checks[g.num_checks];
            c.frame = s.VarS();
            c.chain = s.U64();
            if (!s.Ok())
                return ParseError::Truncated;
            if (!ValidFrame(c.frame))
                return ParseError::BadValue;
            ++g.num_checks;
            break;
        }
        case Section::Query: {
            if (g.num_queries >= kMaxQueries)
                return ParseError::TooMany;
            const Frame f = s.VarS();
            if (!s.Ok())
                return ParseError::Truncated;
            if (!ValidFrame(f))
                return ParseError::BadValue;
            g.queries[g.num_queries++] = f;
            break;
        }
        case Section::Answer: {
            if (g.num_answers >= kMaxAnswers)
                return ParseError::TooMany;
            Answer& a = g.answers[g.num_answers];
            a.frame = s.VarS();
            a.missing = s.U8();
            a.checksum = s.U64();
            a.chain = s.U64();
            a.num_regions = s.U8();
            if (!s.Ok())
                return ParseError::Truncated;
            if (!ValidFrame(a.frame) || a.missing > 1 || a.num_regions > kMaxRegions)
                return ParseError::BadValue;
            for (int k = 0; k < a.num_regions; ++k)
                a.regions[size_t(k)] = s.U64();
            if (!s.Ok())
                return ParseError::Truncated;
            ++g.num_answers;
            break;
        }
        case Section::Delay: {
            g.delay.seq = s.U8();
            g.delay.frame = s.VarS();
            g.delay.delay = s.U8();
            if (!s.Ok())
                return ParseError::Truncated;
            if (!ValidFrame(g.delay.frame) || g.delay.delay > kMaxDelayLimit)
                return ParseError::BadValue;
            g.has_delay = true;
            break;
        }
        case Section::Stats: {
            g.stat_rtt_p90_ms = s.U16();
            g.stat_depth_x16 = s.U8();
            if (!s.Ok())
                return ParseError::Truncated;
            g.has_stats = true;
            break;
        }
        case Section::Vote: {
            if (g.num_votes >= kMaxPlayers)
                return ParseError::TooMany;
            Vote& v = g.votes[g.num_votes];
            v.player = s.U8();
            v.last = s.VarS();
            if (!s.Ok())
                return ParseError::Truncated;
            if (v.player >= kMaxPlayers || !ValidFrameOrNone(v.last))
                return ParseError::BadValue;
            ++g.num_votes;
            break;
        }
        case Section::Leave: {
            if (g.num_leaves >= kMaxPlayers)
                return ParseError::TooMany;
            LeaveAgreed& l = g.leaves[g.num_leaves];
            l.player = s.U8();
            l.frame = s.VarS();
            if (!s.Ok())
                return ParseError::Truncated;
            if (l.player >= kMaxPlayers || !ValidFrame(l.frame))
                return ParseError::BadValue;
            ++g.num_leaves;
            break;
        }
        case Section::Bye: {
            g.bye_frame = s.VarS();
            if (!s.Ok())
                return ParseError::Truncated;
            if (!ValidFrameOrNone(g.bye_frame))
                return ParseError::BadValue;
            g.bye = true;
            break;
        }
        case Section::Suggest: {
            if (g.num_suggests >= kMaxPlayers)
                break; // extra ones are ignored
            Suggest& sg = g.suggests[g.num_suggests];
            sg.player = s.U8();
            sg.from = s.VarS();
            uint8_t raw[8];
            for (uint8_t& b : raw)
                b = s.U8();
            if (!s.Ok())
                return ParseError::Truncated;
            if (sg.player >= kMaxPlayers || !ValidFrame(sg.from))
                return ParseError::BadValue;
            sg.in = Input8::FromBytes(raw);
            ++g.num_suggests;
            break;
        }
        default:
            break; // unknown section from a newer minor revision: skipped
        }
    }
    return r.Ok() ? ParseError::Ok : ParseError::Truncated;
}

ParseError DecodeFeed(Reader& r, SpecFeed& f) {
    f.start = r.VarS();
    f.count = r.U8();
    f.num_players = r.U8();
    if (!r.Ok())
        return ParseError::Truncated;
    if (!ValidFrame(f.start) || f.count > kMaxBlockFrames || f.num_players == 0 || f.num_players > kMaxPlayers ||
        f.start > kMaxWireFrame - kMaxBlockFrames)
        return ParseError::BadValue;
    for (int p = 0; p < f.num_players; ++p)
        if (!DecodeInputs(r, &f.inputs[0][size_t(p)], kMaxPlayers, f.count))
            return ParseError::BadValue;
    const uint8_t fl = r.U8();
    if (!r.Ok())
        return ParseError::Truncated;
    if (fl & ~3u)
        return ParseError::BadValue;
    f.has_check = (fl & 1) != 0;
    f.ended = (fl & 2) != 0;
    if (f.has_check) {
        f.check.frame = r.VarS();
        f.check.chain = r.U64();
        if (!r.Ok())
            return ParseError::Truncated;
        if (!ValidFrame(f.check.frame))
            return ParseError::BadValue;
    }
    if (f.ended) {
        f.end_frame = r.VarS();
        if (!r.Ok())
            return ParseError::Truncated;
        if (!ValidFrameOrNone(f.end_frame))
            return ParseError::BadValue;
    }
    return ParseError::Ok;
}

} // namespace

ParseError Decode(std::span<const uint8_t> data, Packet& out) {
    if (data.size() < kHeaderSize)
        return ParseError::TooShort;
    if (data.size() > kMaxPacket)
        return ParseError::BadValue;
    Reader r(data.data(), data.size());
    if (r.U16() != kMagic)
        return ParseError::BadMagic;
    out.header.version = r.U8();
    const uint8_t type = r.U8();
    out.header.session_tag = r.U32();
    out.header.sender = r.U8();
    if (type < uint8_t(Type::Hello) || type > uint8_t(Type::SpecAck))
        return ParseError::BadType;
    out.header.type = Type(type);
    if (out.header.version != kProtocolVersion)
        return ParseError::BadVersion;
    switch (out.header.type) {
    case Type::Hello: {
        Hello& m = out.hello;
        m.manifest = r.U64();
        m.float_digest = r.U64();
        m.mxcsr = r.U32();
        m.config_hash = r.U64();
        m.nonce = r.U64();
        m.have_yours = r.U8();
        m.ts = r.U32();
        if (!r.Ok())
            return ParseError::Truncated;
        if (m.have_yours > 1)
            return ParseError::BadValue;
        return ParseError::Ok;
    }
    case Type::Reject: {
        Reject& m = out.reject;
        const uint8_t reason = r.U8();
        m.version = r.U8();
        m.manifest = r.U64();
        m.float_digest = r.U64();
        m.mxcsr = r.U32();
        if (!r.Ok())
            return ParseError::Truncated;
        if (reason < uint8_t(RejectReason::Version) || reason > uint8_t(RejectReason::Full))
            return ParseError::BadValue;
        m.reason = RejectReason(reason);
        return ParseError::Ok;
    }
    case Type::Game:
        return DecodeGame(r, out.game);
    case Type::SpecFeed:
        return DecodeFeed(r, out.feed);
    case Type::SpecAck: {
        out.spec_ack.manifest = r.U64();
        out.spec_ack.ack = r.VarS();
        if (!r.Ok())
            return ParseError::Truncated;
        if (!ValidFrameOrNone(out.spec_ack.ack))
            return ParseError::BadValue;
        return ParseError::Ok;
    }
    }
    return ParseError::BadType;
}

size_t AppendSuggests(const Game& m, uint8_t* buf, size_t n, size_t cap) {
    if (n == 0 || n > cap)
        return n;
    size_t end = n;
    for (int i = 0; i < m.num_suggests && i < kMaxPlayers; ++i) {
        Writer w(buf + end, cap - end);
        {
            SectionScope s(w, Section::Suggest);
            const Suggest& sg = m.suggests[size_t(i)];
            w.U8(sg.player);
            w.VarS(sg.from);
            uint8_t raw[8];
            sg.in.ToBytes(raw);
            w.Bytes(raw, 8);
        }
        if (!w.Ok())
            break;
        end += w.Size();
    }
    return end;
}

} // namespace Proto
} // namespace JStars::Netcore
