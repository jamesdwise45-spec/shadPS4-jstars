// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "state_sync.h"

#include <algorithm>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>

#include "jstars/netcore/hash.h"
#include "jstars/netcore/wire.h"

namespace JStars::Net {

using Netcore::HashBytes;
using Netcore::HashCombine;
using Netcore::Reader;
using Netcore::Writer;

namespace {

bool ParseU64(std::string_view t, uint64_t& out) {
    if (t.empty() || t.size() > 24)
        return false;
    char tmp[32];
    std::copy(t.begin(), t.end(), tmp);
    tmp[t.size()] = '\0';
    int base = 10;
    const char* s = tmp;
    if (t.size() > 2 && t[0] == '0' && (t[1] == 'x' || t[1] == 'X')) {
        base = 16;
        s += 2;
    }
    if (*s == '\0' || *s == '-' || *s == '+')
        return false;
    char* end = nullptr;
    errno = 0;
    const unsigned long long v = std::strtoull(s, &end, base);
    if (errno != 0 || end == nullptr || *end != '\0')
        return false;
    out = uint64_t(v);
    return true;
}

std::vector<std::string_view> Words(std::string_view line) {
    std::vector<std::string_view> w;
    size_t i = 0;
    while (i < line.size()) {
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t' || line[i] == '\r'))
            ++i;
        const size_t b = i;
        while (i < line.size() && line[i] != ' ' && line[i] != '\t' && line[i] != '\r')
            ++i;
        if (i > b)
            w.push_back(line.substr(b, i - b));
    }
    return w;
}

void WriteHeader(Writer& w, SyncPacket type, uint64_t nonce) {
    w.U16(kSyncMagic);
    w.U8(kSyncVersion);
    w.U8(uint8_t(type));
    w.U64(nonce);
}

bool ReadHeader(Reader& r, SyncPacket want, uint64_t& nonce) {
    if (r.U16() != kSyncMagic)
        return false;
    if (r.U8() != kSyncVersion)
        return false;
    if (r.U8() != uint8_t(want))
        return false;
    nonce = r.U64();
    return r.Ok();
}

std::string Fmt(const char* f, ...) {
    char b[512];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(b, sizeof b, f, ap);
    va_end(ap);
    return b;
}

constexpr const char* kDefaultV102 =
    "# J-Stars Victory VS+ v1.02 (CUSA01593) netplay sync items: name chain size [seed|check]\n"
    "# Chains from D:/jstars-ps4/research/fightstate_v102.json (M0 run C).\n"
    "grng  eboot+0x7f1bd0->0xf0->0x10->0x10->0x188->0x28->0x78 0x10 seed\n"
    "timer eboot+0x7f1bd0->0xf0->0x10->0x10->0x188->0x80->0x8 0x60 check\n"
    "tf0 eboot+0x7e5bb8->0xd0->0x60->0x58 0x78 check\n"
    "st0 eboot+0x7e5bb8->0xd0->0x90->0x58 0x1e8 check\n"
    "tf1 eboot+0x7e5bb8->0xd8->0x60->0x58 0x78 check\n"
    "st1 eboot+0x7e5bb8->0xd8->0x90->0x58 0x1e8 check\n"
    "tf2 eboot+0x7e5bb8->0xe0->0x60->0x58 0x78 check\n"
    "st2 eboot+0x7e5bb8->0xe0->0x90->0x58 0x1e8 check\n"
    "tf3 eboot+0x7e5bb8->0xe8->0x60->0x58 0x78 check\n"
    "st3 eboot+0x7e5bb8->0xe8->0x90->0x58 0x1e8 check\n"
    "tf4 eboot+0x7e5bb8->0xf0->0x60->0x58 0x78 check\n"
    "st4 eboot+0x7e5bb8->0xf0->0x90->0x58 0x1e8 check\n"
    "tf5 eboot+0x7e5bb8->0xf8->0x60->0x58 0x78 check\n"
    "st5 eboot+0x7e5bb8->0xf8->0x90->0x58 0x1e8 check\n"
    "tf6 eboot+0x7e5bb8->0x100->0x60->0x58 0x78 check\n"
    "st6 eboot+0x7e5bb8->0x100->0x90->0x58 0x1e8 check\n"
    "tf7 eboot+0x7e5bb8->0x108->0x60->0x58 0x78 check\n"
    "st7 eboot+0x7e5bb8->0x108->0x90->0x58 0x1e8 check\n"
    "tf8 eboot+0x7e5bb8->0x110->0x60->0x58 0x78 check\n"
    "st8 eboot+0x7e5bb8->0x110->0x90->0x58 0x1e8 check\n";

} // namespace

// ------------------------------------------------------------------------------------------------------------ chains

bool ParseChain(std::string_view text, Chain& out) {
    out = Chain{};
    if (text.empty())
        return false;
    size_t pos = text.find("->");
    const std::string_view base = text.substr(0, pos);
    const size_t plus = base.find('+');
    if (plus == std::string_view::npos) {
        if (!ParseU64(base, out.base))
            return false;
    } else {
        out.module = std::string(base.substr(0, plus));
        if (out.module.empty() || !ParseU64(base.substr(plus + 1), out.base))
            return false;
    }
    while (pos != std::string_view::npos) {
        const size_t next = text.find("->", pos + 2);
        const std::string_view off =
            text.substr(pos + 2, next == std::string_view::npos ? std::string_view::npos : next - pos - 2);
        uint64_t v = 0;
        if (!ParseU64(off, v))
            return false;
        out.offsets.push_back(v);
        if (out.offsets.size() > 16)
            return false;
        pos = next;
    }
    return true;
}

bool ResolveChain(const Chain& c, const GuestAccess& g, uint64_t& addr) {
    uint64_t a = c.base;
    if (!c.module.empty()) {
        uint64_t b = 0;
        if (!g.module_base || !g.module_base(c.module, b))
            return false;
        a = b + c.base;
    }
    for (const uint64_t off : c.offsets) {
        uint64_t ptr = 0;
        if (!g.read || !g.read(a, &ptr, sizeof ptr) || ptr == 0)
            return false;
        a = ptr + off;
    }
    addr = a;
    return true;
}

// ------------------------------------------------------------------------------------------------------------- lists

bool ParseItemList(std::string_view text, std::vector<SyncItem>& out, std::string& err) {
    out.clear();
    err.clear();
    uint32_t seed_bytes = 0;
    int line_no = 0;
    size_t i = 0;
    while (i <= text.size()) {
        size_t e = text.find('\n', i);
        if (e == std::string_view::npos)
            e = text.size();
        const std::string_view line = text.substr(i, e - i);
        i = e + 1;
        ++line_no;
        const auto w = Words(line);
        if (w.empty() || w[0][0] == '#')
            continue;
        auto fail = [&](const char* why) {
            err = Fmt("line %d: %s", line_no, why);
            out.clear();
            return false;
        };
        if (w.size() < 3 || w.size() > 4)
            return fail("expected: name chain size [seed|check]");
        SyncItem it;
        it.name = std::string(w[0]);
        if (it.name.size() > kMaxSyncName)
            return fail("name longer than 31 characters");
        for (const char ch : it.name)
            if (ch < 0x21 || ch > 0x7E || ch == ',')
                return fail("name has a character other than printable ASCII");
        for (const auto& o : out)
            if (o.name == it.name)
                return fail("name used twice");
        Chain c;
        if (!ParseChain(w[1], c))
            return fail("chain does not parse (<module>+0x<off> or 0x<abs>, then ->0x<off> hops)");
        it.chain = std::string(w[1]);
        uint64_t size = 0;
        if (!ParseU64(w[2], size) || size == 0)
            return fail("size must be a number above 0");
        if (w.size() == 4) {
            if (w[3] == "seed")
                it.seed = true;
            else if (w[3] != "check")
                return fail("4th word must be seed or check");
        }
        if (it.seed) {
            if (size > kMaxSeedItemBytes)
                return fail("seed item larger than 512 bytes");
            seed_bytes += uint32_t(size);
            if (seed_bytes > kMaxSeedBytes)
                return fail("seed items larger than 1024 bytes together");
            size_t nseed = 1;
            for (const auto& o : out)
                nseed += o.seed ? 1 : 0;
            if (nseed > kMaxSeedEntries)
                return fail("more than 16 seed items");
        } else if (size > kMaxCheckItemBytes) {
            return fail("check item larger than 16 MiB");
        }
        it.size = uint32_t(size);
        if (out.size() >= kMaxSyncItems)
            return fail("more than 64 items");
        out.push_back(std::move(it));
    }
    if (out.empty()) {
        err = "no items";
        return false;
    }
    return true;
}

size_t AppendCheckItems(std::vector<SyncItem>& items, const std::vector<SyncItem>& more) {
    size_t n = 0;
    for (const auto& m : more) {
        if (items.size() >= kMaxSyncItems)
            break;
        bool dup = false;
        for (const auto& i : items)
            dup |= i.name == m.name;
        if (dup || m.size == 0 || m.size > kMaxCheckItemBytes)
            continue;
        SyncItem c = m;
        c.seed = false;
        items.push_back(std::move(c));
        ++n;
    }
    return n;
}

const char* DefaultItemsV102Text() {
    return kDefaultV102;
}

std::vector<SyncItem> DefaultItemsV102() {
    std::vector<SyncItem> v;
    std::string err;
    ParseItemList(kDefaultV102, v, err);
    return v;
}

uint64_t ItemListHash(const std::vector<SyncItem>& items) {
    uint64_t h = HashBytes("jstars-sync-items", 17);
    for (const auto& i : items) {
        h = HashCombine(h, HashBytes(i.name.data(), i.name.size()));
        h = HashCombine(h, HashBytes(i.chain.data(), i.chain.size()));
        h = HashCombine(h, (uint64_t(i.size) << 1) | (i.seed ? 1 : 0));
    }
    return h;
}

// ----------------------------------------------------------------------------------------------------------- packets

bool IsSyncPacket(const uint8_t* p, size_t n) {
    return p != nullptr && n >= 2 && p[0] == 'J' && p[1] == 'S';
}

uint64_t SeedHash(const SeedMsg& m) {
    uint64_t h = HashCombine(HashCombine(m.seq, uint64_t(uint32_t(m.frame))), m.list_hash);
    for (const auto& e : m.entries)
        h = HashCombine(h, HashBytes(e.bytes.data(), e.bytes.size(), e.item));
    return h;
}

size_t EncodeSeed(uint64_t nonce, const SeedMsg& m, uint8_t* buf, size_t cap) {
    if (m.entries.size() > kMaxSeedEntries)
        return 0;
    Writer w(buf, cap);
    WriteHeader(w, SyncPacket::Seed, nonce);
    w.U32(m.seq);
    w.U32(uint32_t(m.frame));
    w.U64(m.list_hash);
    w.U8(uint8_t(m.entries.size()));
    for (const auto& e : m.entries) {
        if (e.bytes.size() > kMaxSeedItemBytes)
            return 0;
        w.U8(e.item);
        w.U16(uint16_t(e.bytes.size()));
        w.Bytes(e.bytes.data(), e.bytes.size());
    }
    w.U64(SeedHash(m));
    return w.Ok() ? w.Size() : 0;
}

bool DecodeSeed(std::span<const uint8_t> data, uint64_t& nonce, SeedMsg& out) {
    Reader r(data.data(), data.size());
    if (!ReadHeader(r, SyncPacket::Seed, nonce))
        return false;
    out = SeedMsg{};
    out.seq = r.U32();
    out.frame = int32_t(r.U32());
    out.list_hash = r.U64();
    const uint8_t n = r.U8();
    if (!r.Ok() || n > kMaxSeedEntries)
        return false;
    for (uint8_t k = 0; k < n; ++k) {
        SeedEntry e;
        e.item = r.U8();
        const uint16_t sz = r.U16();
        if (!r.Ok() || sz > kMaxSeedItemBytes)
            return false;
        e.bytes.resize(sz);
        if (sz && !r.Bytes(e.bytes.data(), sz))
            return false;
        out.entries.push_back(std::move(e));
    }
    out.hash = r.U64();
    return r.Ok() && out.hash == SeedHash(out);
}

size_t EncodeSeedAck(uint64_t nonce, uint32_t seq, uint8_t* buf, size_t cap) {
    Writer w(buf, cap);
    WriteHeader(w, SyncPacket::SeedAck, nonce);
    w.U32(seq);
    return w.Ok() ? w.Size() : 0;
}

bool DecodeSeedAck(std::span<const uint8_t> data, uint64_t& nonce, uint32_t& seq) {
    Reader r(data.data(), data.size());
    if (!ReadHeader(r, SyncPacket::SeedAck, nonce))
        return false;
    seq = r.U32();
    return r.Ok();
}

size_t EncodeCheck(uint64_t nonce, uint64_t list_hash, std::span<const CheckReport> reports, uint8_t* buf,
                   size_t cap) {
    Writer w(buf, cap);
    WriteHeader(w, SyncPacket::Check, nonce);
    w.U64(list_hash);
    const size_t count_at = w.Size();
    w.U8(0);
    if (!w.Ok())
        return 0;
    uint8_t count = 0;
    for (size_t k = reports.size(); k-- > 0 && count < 8;) {
        const CheckReport& c = reports[k];
        if (c.hashes.size() > kMaxSyncItems)
            return 0;
        const size_t before = w.Size();
        w.U32(uint32_t(c.frame));
        w.U64(c.resolved);
        w.U8(uint8_t(c.hashes.size()));
        for (const uint64_t h : c.hashes)
            w.U64(h);
        if (!w.Ok()) {
            w.Rewind(before);
            break;
        }
        ++count;
    }
    if (count == 0)
        return 0;
    buf[count_at] = count;
    return w.Size();
}

bool DecodeCheck(std::span<const uint8_t> data, uint64_t& nonce, uint64_t& list_hash, std::vector<CheckReport>& out) {
    Reader r(data.data(), data.size());
    if (!ReadHeader(r, SyncPacket::Check, nonce))
        return false;
    out.clear();
    list_hash = r.U64();
    const uint8_t n = r.U8();
    if (!r.Ok() || n == 0 || n > 8)
        return false;
    for (uint8_t k = 0; k < n; ++k) {
        CheckReport c;
        c.frame = int32_t(r.U32());
        c.resolved = r.U64();
        const uint8_t m = r.U8();
        if (!r.Ok() || m > kMaxSyncItems)
            return false;
        c.hashes.resize(m);
        for (uint8_t i = 0; i < m; ++i)
            c.hashes[i] = r.U64();
        if (!r.Ok())
            return false;
        out.push_back(std::move(c));
    }
    return true;
}

// -------------------------------------------------------------------------------------------------------------- sync

StateSync::StateSync(StateSyncConfig cfg, Netcore::Transport& transport, GuestAccess guest, LogFn log)
    : cfg_(std::move(cfg)), tr_(transport), guest_(std::move(guest)), log_(std::move(log)) {
    if (cfg_.items.size() > kMaxSyncItems)
        cfg_.items.resize(kMaxSyncItems);
    list_hash_ = ItemListHash(cfg_.items);
    st_.resize(cfg_.items.size());
    part_first_.assign(cfg_.items.size(), -1);
    for (size_t i = 0; i < cfg_.items.size(); ++i) {
        st_[i].parsed = ParseChain(cfg_.items[i].chain, st_[i].chain);
        if (!st_[i].parsed)
            Log(Level::Error, Fmt("state sync: item %s: chain does not parse, skipped", cfg_.items[i].name.c_str()));
    }
    buf_.resize(kSyncPacketCap);
    size_t nseed = 0;
    for (const auto& i : cfg_.items)
        nseed += i.seed ? 1 : 0;
    Log(Level::Info, Fmt("state sync: %s, %zu items (%zu seed), list %016llx, check every %d frames",
                         cfg_.host ? "host sends seeds" : "joiner applies seeds", cfg_.items.size(), nseed,
                         (unsigned long long)list_hash_, cfg_.check_interval));
}

void StateSync::Log(Level l, const std::string& s) const {
    if (log_)
        log_(l, s);
}

std::string StateSync::Hex(const uint8_t* p, size_t n, size_t max) {
    std::string s;
    const size_t shown = std::min(n, max);
    char b[16];
    size_t i = 0;
    for (; i + 4 <= shown; i += 4) {
        const uint32_t v = uint32_t(p[i]) | (uint32_t(p[i + 1]) << 8) | (uint32_t(p[i + 2]) << 16) |
                           (uint32_t(p[i + 3]) << 24);
        std::snprintf(b, sizeof b, "%s%08x", s.empty() ? "" : " ", v);
        s += b;
    }
    for (; i < shown; ++i) {
        std::snprintf(b, sizeof b, "%s%02x", (s.empty() || (i % 4)) ? "" : " ", p[i]);
        s += b;
    }
    if (n > shown)
        s += Fmt(" ... (%zu bytes)", n);
    return s;
}

void StateSync::Send(const uint8_t* p, size_t n) {
    if (n)
        tr_.Send(cfg_.peer_address, std::span<const uint8_t>(p, n));
}

void StateSync::Detect(int32_t frame, int64_t now_us) {
    std::vector<uint8_t> events;
    int moved_checks = 0;
    for (size_t i = 0; i < st_.size(); ++i) {
        ItemState& s = st_[i];
        if (!s.parsed)
            continue;
        uint64_t a = 0;
        if (!ResolveChain(s.chain, guest_, a)) {
            s.resolved = false;
            continue;
        }
        const bool ev = !s.resolved || a != s.addr;
        s.resolved = true;
        s.addr = a;
        if (!ev)
            continue;
        if (cfg_.items[i].seed) {
            events.push_back(uint8_t(i));
            Log(Level::Info, Fmt("state sync: seed item %s at %#llx before frame %d", cfg_.items[i].name.c_str(),
                                 (unsigned long long)a, frame));
        } else {
            ++moved_checks;
        }
    }
    if (moved_checks)
        Log(Level::Info, Fmt("state sync: %d check parts resolved or moved before frame %d", moved_checks, frame));
    first_boundary_ = false;
    if (events.empty())
        return;
    ++seq_;
    ++stats_.events;
    if (cfg_.host) {
        SeedMsg m;
        m.seq = seq_;
        m.frame = frame;
        m.list_hash = list_hash_;
        std::string text;
        for (const uint8_t i : events) {
            SeedEntry e;
            e.item = i;
            e.bytes.resize(cfg_.items[i].size);
            if (!guest_.read || !guest_.read(st_[i].addr, e.bytes.data(), e.bytes.size())) {
                Log(Level::Error, Fmt("state sync: cannot read %s at %#llx; not in seed %u",
                                      cfg_.items[i].name.c_str(), (unsigned long long)st_[i].addr, seq_));
                continue;
            }
            text += Fmt("%s%s = %s", text.empty() ? "" : "; ", cfg_.items[i].name.c_str(),
                        Hex(e.bytes.data(), e.bytes.size()).c_str());
            m.entries.push_back(std::move(e));
        }
        m.hash = SeedHash(m);
        if (seed_observer_) {
            for (const SeedEntry& e : m.entries)
                seed_observer_(frame, e.item, e.bytes, true);
        }
        const size_t n = EncodeSeed(cfg_.nonce, m, buf_.data(), buf_.size());
        Send(buf_.data(), n);
        ++stats_.seeds_sent;
        ++stats_.seed_packets;
        last_resend_us_ = now_us;
        Log(Level::Info, Fmt("state sync: seed %u sent at frame %d: %s (hash %016llx)", seq_, frame, text.c_str(),
                             (unsigned long long)m.hash));
        unacked_[seq_] = std::move(m);
        while (unacked_.size() > 32)
            unacked_.erase(unacked_.begin());
    } else {
        waiting_seq_ = seq_;
        waiting_frame_ = frame;
        wait_start_us_ = now_us;
        if (!inbox_.count(seq_))
            Log(Level::Info, Fmt("state sync: frame %d waits for seed %u from the host", frame, seq_));
    }
}

bool StateSync::ApplySeed(const SeedMsg& m, int32_t frame) {
    if (m.list_hash != list_hash_) {
        ++stats_.seed_rejects;
        Log(Level::Error, Fmt("state sync: seed %u not applied: the host uses another item list "
                              "(JSTARS_NETPLAY_SEED_LIST must match on both PCs)",
                              m.seq));
        return false;
    }
    if (m.frame != frame) {
        ++stats_.seed_frame_mismatches;
        Log(Level::Warning, Fmt("state sync: seed %u is from host frame %d, applied here before frame %d "
                                "(the copies reached this point on different frames)",
                                m.seq, m.frame, frame));
    }
    bool ok = true;
    std::vector<uint8_t> old, back;
    for (const auto& e : m.entries) {
        if (e.item >= cfg_.items.size() || !cfg_.items[e.item].seed || e.bytes.size() != cfg_.items[e.item].size) {
            ok = false;
            ++stats_.seed_rejects;
            Log(Level::Error, Fmt("state sync: seed %u: entry for item %u does not match the list", m.seq, e.item));
            continue;
        }
        const SyncItem& it = cfg_.items[e.item];
        ItemState& s = st_[e.item];
        uint64_t a = 0;
        if (!s.parsed || !ResolveChain(s.chain, guest_, a)) {
            ok = false;
            ++stats_.seed_rejects;
            Log(Level::Error,
                Fmt("state sync: seed %u: %s does not resolve here before frame %d; not applied", m.seq,
                    it.name.c_str(), frame));
            continue;
        }
        s.resolved = true;
        s.addr = a;
        old.assign(e.bytes.size(), 0);
        if (guest_.read)
            guest_.read(a, old.data(), old.size());
        back.assign(e.bytes.size(), 0);
        if (!guest_.write || !guest_.write(a, e.bytes.data(), e.bytes.size()) || !guest_.read ||
            !guest_.read(a, back.data(), back.size()) || back != e.bytes) {
            ok = false;
            ++stats_.seed_rejects;
            Log(Level::Error, Fmt("state sync: seed %u: writing %s at %#llx failed", m.seq, it.name.c_str(),
                                  (unsigned long long)a));
            continue;
        }
        if (seed_observer_)
            seed_observer_(frame, e.item, e.bytes, false);
        Log(Level::Info, Fmt("state sync: seed %u applied before frame %d: %s = %s (was %s)", m.seq, frame,
                             it.name.c_str(), Hex(e.bytes.data(), e.bytes.size()).c_str(),
                             Hex(old.data(), old.size()).c_str()));
    }
    if (ok)
        ++stats_.seeds_applied;
    return ok;
}

Gate StateSync::AtBoundary(int32_t frame, int64_t now_us) {
    if (frame != cur_frame_) {
        cur_frame_ = frame;
        Detect(frame, now_us);
        check_due_ = cfg_.check_interval > 0 && frame > 0 && frame % cfg_.check_interval == 0;
    }
    if (waiting_seq_ != 0) {
        auto it = inbox_.find(waiting_seq_);
        if (it != inbox_.end()) {
            ApplySeed(it->second, frame);
            applied_upto_ = std::max(applied_upto_, waiting_seq_);
            inbox_.erase(it);
            waiting_seq_ = 0;
        } else if (now_us - wait_start_us_ >= int64_t(cfg_.seed_wait_ms) * 1000) {
            ++stats_.seed_timeouts;
            Log(Level::Warning, Fmt("state sync: seed %u did not arrive within %d ms; frame %d runs without it",
                                    waiting_seq_, cfg_.seed_wait_ms, frame));
            applied_upto_ = std::max(applied_upto_, waiting_seq_);
            waiting_seq_ = 0;
        } else {
            ++stats_.holds;
            return Gate::Hold;
        }
    }
    if (check_due_) {
        check_due_ = false;
        RunCheck(frame, now_us);
    }
    return Gate::Proceed;
}

void StateSync::RunCheck(int32_t frame, int64_t now_us) {
    CheckReport c;
    c.frame = frame;
    c.hashes.assign(cfg_.items.size(), 0);
    std::vector<uint8_t> bytes;
    for (size_t i = 0; i < cfg_.items.size(); ++i) {
        ItemState& s = st_[i];
        if (!s.parsed)
            continue;
        uint64_t a = 0;
        if (!ResolveChain(s.chain, guest_, a))
            continue;
        bytes.resize(cfg_.items[i].size);
        if (!guest_.read || !guest_.read(a, bytes.data(), bytes.size()))
            continue;
        c.resolved |= uint64_t(1) << i;
        c.hashes[i] = HashBytes(bytes.data(), bytes.size());
    }
    local_[frame] = std::move(c);
    while (local_.size() > 8)
        local_.erase(local_.begin());
    ++stats_.checks_local;
    SendCheck(now_us);
    Compare();
}

void StateSync::SendCheck(int64_t now_us) {
    if (local_.empty())
        return;
    std::vector<CheckReport> newest;
    auto it = local_.end();
    for (int k = 0; k < 3 && it != local_.begin(); ++k)
        newest.insert(newest.begin(), (--it)->second);
    const size_t n = EncodeCheck(cfg_.nonce, list_hash_, newest, buf_.data(), buf_.size());
    Send(buf_.data(), n);
    last_check_send_us_ = now_us;
}

void StateSync::Compare() {
    for (const auto& [f, mine] : local_) {
        if (f <= last_compared_)
            continue;
        const auto r = remote_.find(f);
        if (r == remote_.end())
            continue;
        last_compared_ = f;
        const CheckReport& theirs = r->second;
        ++stats_.checks_compared;
        std::string parts;
        int nbad = 0;
        const size_t n = std::min(mine.hashes.size(), theirs.hashes.size());
        for (size_t i = 0; i < n; ++i) {
            const bool rm = (mine.resolved >> i) & 1, rt = (theirs.resolved >> i) & 1;
            const char* note = nullptr;
            if (rm != rt)
                note = rm ? " (resolved here only)" : " (resolved on the other PC only)";
            else if (rm && mine.hashes[i] != theirs.hashes[i])
                note = "";
            if (!note)
                continue;
            ++nbad;
            if (nbad <= 12)
                parts += (parts.empty() ? "" : ", ") + cfg_.items[i].name + note;
            if (part_first_[i] < 0) {
                part_first_[i] = f;
                if (stats_.first_desync_frame >= 0)
                    Log(Level::Warning, Fmt("state sync: desync at frame %d: %s%s (first time for this part)", f,
                                            cfg_.items[i].name.c_str(), note));
            }
        }
        if (nbad > 12)
            parts += Fmt(" and %d more", nbad - 12);
        if (nbad == 0) {
            ++stats_.checks_ok;
            if (stats_.checks_ok == 1 || stats_.checks_ok % 10 == 0)
                Log(Level::Info, Fmt("state sync: check at frame %d OK (%zu parts, %u checks OK so far)", f, n,
                                     stats_.checks_ok));
            continue;
        }
        ++stats_.check_mismatches;
        if (stats_.first_desync_frame < 0) {
            stats_.first_desync_frame = f;
            stats_.first_desync_parts = parts;
            Log(Level::Warning, Fmt("state sync: desync at frame %d: %s", f, parts.c_str()));
        }
    }
    while (remote_.size() > 16)
        remote_.erase(remote_.begin());
}

void StateSync::OnPacket(const uint8_t* p, size_t n, int64_t now_us) {
    (void)now_us;
    if (!IsSyncPacket(p, n) || n < 12)
        return;
    const std::span<const uint8_t> data(p, n);
    const SyncPacket type = SyncPacket(p[3]);
    if (p[2] != kSyncVersion)
        return;
    uint64_t nonce = 0;
    switch (type) {
    case SyncPacket::Seed: {
        if (cfg_.host)
            return;
        SeedMsg m;
        if (!DecodeSeed(data, nonce, m)) {
            if (nonce == cfg_.nonce) {
                ++stats_.seed_rejects;
                Log(Level::Warning, "state sync: a seed packet failed its hash; waiting for the resend");
            }
            return;
        }
        if (nonce != cfg_.nonce)
            return;
        const size_t k = EncodeSeedAck(cfg_.nonce, m.seq, buf_.data(), buf_.size());
        Send(buf_.data(), k);
        if (m.seq <= applied_upto_ || inbox_.count(m.seq) || m.seq == 0)
            return; // duplicate, or late after its frame ran without it
        ++stats_.seeds_received;
        inbox_[m.seq] = std::move(m);
        while (inbox_.size() > 64)
            inbox_.erase(inbox_.begin());
        return;
    }
    case SyncPacket::SeedAck: {
        uint32_t seq = 0;
        if (!cfg_.host || !DecodeSeedAck(data, nonce, seq) || nonce != cfg_.nonce)
            return;
        if (unacked_.erase(seq)) {
            ++stats_.seeds_acked;
            Log(Level::Info, Fmt("state sync: seed %u acknowledged by the joiner", seq));
        }
        return;
    }
    case SyncPacket::Check: {
        uint64_t lh = 0;
        std::vector<CheckReport> reps;
        if (!DecodeCheck(data, nonce, lh, reps) || nonce != cfg_.nonce)
            return;
        if (lh != list_hash_) {
            stats_.list_mismatch = true;
            if (!warned_list_) {
                warned_list_ = true;
                Log(Level::Error, "state sync: the other PC checks another item list; sync check off "
                                  "(JSTARS_NETPLAY_SEED_LIST / JSTARS_NETPLAY_SYNC_M0 must match on both PCs)");
            }
            return;
        }
        for (auto& c : reps)
            if (c.hashes.size() == cfg_.items.size() && c.frame > last_compared_ && !remote_.count(c.frame))
                remote_[c.frame] = std::move(c);
        Compare();
        return;
    }
    }
}

void StateSync::Poll(int64_t now_us) {
    if (cfg_.host && !unacked_.empty() && now_us - last_resend_us_ >= int64_t(cfg_.resend_ms) * 1000) {
        last_resend_us_ = now_us;
        int sent = 0;
        for (const auto& [seq, m] : unacked_) {
            if (++sent > 8)
                break;
            const size_t n = EncodeSeed(cfg_.nonce, m, buf_.data(), buf_.size());
            Send(buf_.data(), n);
            ++stats_.seed_packets;
        }
    }
    if (!local_.empty() && now_us - last_check_send_us_ >= int64_t(cfg_.check_resend_ms) * 1000)
        SendCheck(now_us);
}

} // namespace JStars::Net
