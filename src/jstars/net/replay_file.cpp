// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "replay_file.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string_view>

namespace JStars::Net::Replay {

namespace fs = std::filesystem;
using Netcore::Frame;
using Netcore::Input8;
using Netcore::kNoFrame;

namespace {

fs::path U8Path(const std::string& s) {
    return fs::path(std::u8string(s.begin(), s.end()));
}

void PutU16(std::vector<uint8_t>& o, uint16_t v) {
    o.push_back(uint8_t(v));
    o.push_back(uint8_t(v >> 8));
}
void PutU32(std::vector<uint8_t>& o, uint32_t v) {
    for (int i = 0; i < 4; ++i) {
        o.push_back(uint8_t(v >> (8 * i)));
    }
}
void PutU64(std::vector<uint8_t>& o, uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        o.push_back(uint8_t(v >> (8 * i)));
    }
}
uint32_t GetU32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
uint64_t GetU64(const uint8_t* p) {
    return uint64_t(GetU32(p)) | (uint64_t(GetU32(p + 4)) << 32);
}
void PutBytes(std::vector<uint8_t>& o, const void* p, size_t n) {
    const auto* b = static_cast<const uint8_t*>(p);
    o.insert(o.end(), b, b + n);
}
void PutStr(std::vector<uint8_t>& o, const std::string& s) {
    PutVaru(o, s.size());
    PutBytes(o, s.data(), s.size());
}

// Bounds-checked cursor over a record body.
struct Cur {
    const uint8_t* p;
    const uint8_t* end;
    bool ok = true;
    uint64_t Varu() {
        uint64_t v = 0;
        if (!ok || !GetVaru(p, end, v)) {
            ok = false;
        }
        return v;
    }
    uint8_t U8() {
        if (!ok || p >= end) {
            ok = false;
            return 0;
        }
        return *p++;
    }
    uint64_t U64() {
        if (!ok || end - p < 8) {
            ok = false;
            return 0;
        }
        const uint64_t v = GetU64(p);
        p += 8;
        return v;
    }
    const uint8_t* Take(size_t n) {
        if (!ok || size_t(end - p) < n) {
            ok = false;
            return nullptr;
        }
        const uint8_t* r = p;
        p += n;
        return r;
    }
    std::string Str() {
        const uint64_t n = Varu();
        if (!ok || n > uint64_t(end - p)) {
            ok = false;
            return {};
        }
        std::string s(reinterpret_cast<const char*>(p), size_t(n));
        p += n;
        return s;
    }
    Frame FrameNo() {
        const uint64_t v = Varu();
        if (v > uint64_t(Netcore::kFrameMax)) {
            ok = false;
        }
        return Frame(v);
    }
};

void Field(std::vector<uint8_t>& o, HeaderKey k, const void* p, size_t n) {
    o.push_back(uint8_t(k));
    PutVaru(o, n);
    PutBytes(o, p, n);
}
void FieldStr(std::vector<uint8_t>& o, HeaderKey k, const std::string& s) {
    Field(o, k, s.data(), s.size());
}
void FieldU64(std::vector<uint8_t>& o, HeaderKey k, uint64_t v) {
    std::vector<uint8_t> b;
    PutU64(b, v);
    Field(o, k, b.data(), b.size());
}
void FieldU32(std::vector<uint8_t>& o, HeaderKey k, uint32_t v) {
    std::vector<uint8_t> b;
    PutU32(b, v);
    Field(o, k, b.data(), b.size());
}
void FieldU8(std::vector<uint8_t>& o, HeaderKey k, uint8_t v) {
    Field(o, k, &v, 1);
}

bool ParseHeaderFields(const uint8_t* p, const uint8_t* end, Header& h) {
    Cur c{p, end};
    while (c.ok && c.p < c.end) {
        const uint8_t key = c.U8();
        const uint64_t n = c.Varu();
        const uint8_t* v = c.Take(size_t(n));
        if (!c.ok) {
            return false;
        }
        const std::string s(reinterpret_cast<const char*>(v), size_t(n));
        const auto u64 = [&] { return n >= 8 ? GetU64(v) : 0; };
        const auto u32 = [&] { return n >= 4 ? GetU32(v) : 0; };
        const auto u8 = [&] { return n >= 1 ? v[0] : uint8_t(0); };
        switch (static_cast<HeaderKey>(key)) {
        case HeaderKey::BuildLabel: h.build_label = s; break;
        case HeaderKey::BuildId: h.build_id = u64(); break;
        case HeaderKey::Mode: h.mode = s; break;
        case HeaderKey::Side: h.side = s; break;
        case HeaderKey::SessionId: h.session_id = u64(); break;
        case HeaderKey::Title: h.title = s; break;
        case HeaderKey::GameVersion: h.game_version = u32(); break;
        case HeaderKey::ConfigText: h.config_text = s; break;
        case HeaderKey::ConfigDigest: h.config_digest = u64(); break;
        case HeaderKey::Env: h.env = ParseEnvText(s); break;
        case HeaderKey::EpochUs: h.epoch_us = u64(); break;
        case HeaderKey::Window: h.window = u32(); break;
        case HeaderKey::Players: h.players = u8(); break;
        case HeaderKey::LocalPlayer: h.local_player = u8(); break;
        case HeaderKey::CheckEvery: h.check_every = u32(); break;
        case HeaderKey::ClockAtStart: h.clock_at_start = u64(); break;
        case HeaderKey::Netplay: h.netplay = u8(); break;
        case HeaderKey::Created: h.created = s; break;
        case HeaderKey::FightState: h.fightstate = s; break;
        case HeaderKey::SeedListHash: h.seed_list_hash = u64(); break;
        case HeaderKey::Boundary: h.boundary = s; break;
        case HeaderKey::FlushFrames: h.flush_frames = u32(); break;
        case HeaderKey::Det: h.det = s; break;
        case HeaderKey::PadUsers: h.pad_users = u8(); break;
        case HeaderKey::SaveDigest:
            h.save_digest = u64();
            h.has_save = n >= 8;
            break;
        case HeaderKey::SaveFiles: h.save_files = u32(); break;
        case HeaderKey::FrameFlags: h.frame_flags = u32(); break;
        default: break; // a newer writer's field
        }
    }
    return c.ok;
}

constexpr uint8_t kMaskLocal = 4, kMaskMiss = 8, kMaskNoLocal = 64, kMaskPredicting = 128;

} // namespace

// ------------------------------------------------------------------------------------------------- helpers

uint32_t Crc32(const uint8_t* p, size_t n, uint32_t crc) {
    static const auto table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            }
            t[i] = c;
        }
        return t;
    }();
    crc = ~crc;
    for (size_t i = 0; i < n; ++i) {
        crc = table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    }
    return ~crc;
}

void PutVaru(std::vector<uint8_t>& o, uint64_t v) {
    while (v >= 0x80) {
        o.push_back(uint8_t(v | 0x80));
        v >>= 7;
    }
    o.push_back(uint8_t(v));
}

bool GetVaru(const uint8_t*& p, const uint8_t* end, uint64_t& v) {
    v = 0;
    for (int shift = 0; shift < 64; shift += 7) {
        if (p >= end) {
            return false;
        }
        const uint8_t b = *p++;
        v |= uint64_t(b & 0x7F) << shift;
        if ((b & 0x80) == 0) {
            return true;
        }
    }
    return false;
}

uint8_t DiffFields(const Input8& a, const Input8& b) {
    uint8_t f = 0;
    f |= a.buttons != b.buttons ? kFieldButtons : 0;
    f |= a.lx != b.lx ? kFieldLx : 0;
    f |= a.ly != b.ly ? kFieldLy : 0;
    f |= a.rx != b.rx ? kFieldRx : 0;
    f |= a.ry != b.ry ? kFieldRy : 0;
    f |= a.flags != b.flags ? kFieldFlags : 0;
    f |= a.aux != b.aux ? kFieldAux : 0;
    return f;
}

std::string FieldNames(uint8_t fields) {
    static constexpr const char* kNames[] = {"buttons", "lx", "ly", "rx", "ry", "flags", "aux"};
    std::string s;
    for (int i = 0; i < 7; ++i) {
        if (fields & (1u << i)) {
            s += (s.empty() ? "" : "+");
            s += kNames[i];
        }
    }
    return s.empty() ? std::string("none") : s;
}

const char* EventKindName(uint8_t k) {
    static constexpr const char* kNames[] = {"note", "voice", "phase", "desync", "handshake", "audio", "cap", "gap"};
    return k < std::size(kNames) ? kNames[k] : "unknown";
}

void LocalRaw::ToBytes(uint8_t out[kBytes]) const {
    for (int i = 0; i < 4; ++i) {
        out[i] = uint8_t(buttons >> (8 * i));
    }
    out[4] = lx;
    out[5] = ly;
    out[6] = rx;
    out[7] = ry;
    out[8] = l2;
    out[9] = r2;
    out[10] = touch;
    out[11] = flags;
}

LocalRaw LocalRaw::FromBytes(const uint8_t in[kBytes]) {
    LocalRaw r;
    r.buttons = GetU32(in);
    r.lx = in[4];
    r.ly = in[5];
    r.rx = in[6];
    r.ry = in[7];
    r.l2 = in[8];
    r.r2 = in[9];
    r.touch = in[10];
    r.flags = in[11];
    return r;
}

std::vector<uint8_t> EncodeHeader(const Header& h) {
    std::vector<uint8_t> f;
    FieldStr(f, HeaderKey::BuildLabel, h.build_label);
    FieldU64(f, HeaderKey::BuildId, h.build_id);
    FieldStr(f, HeaderKey::Mode, h.mode);
    FieldStr(f, HeaderKey::Side, h.side);
    FieldU64(f, HeaderKey::SessionId, h.session_id);
    FieldStr(f, HeaderKey::Title, h.title);
    FieldU32(f, HeaderKey::GameVersion, h.game_version);
    FieldStr(f, HeaderKey::ConfigText, h.config_text);
    FieldU64(f, HeaderKey::ConfigDigest, h.config_digest);
    FieldStr(f, HeaderKey::Env, EnvText(h.env));
    FieldU64(f, HeaderKey::EpochUs, h.epoch_us);
    FieldU32(f, HeaderKey::Window, h.window);
    FieldU8(f, HeaderKey::Players, h.players);
    FieldU8(f, HeaderKey::LocalPlayer, h.local_player);
    FieldU32(f, HeaderKey::CheckEvery, h.check_every);
    FieldU64(f, HeaderKey::ClockAtStart, h.clock_at_start);
    FieldU8(f, HeaderKey::Netplay, h.netplay);
    FieldStr(f, HeaderKey::Created, h.created);
    FieldStr(f, HeaderKey::FightState, h.fightstate);
    FieldU64(f, HeaderKey::SeedListHash, h.seed_list_hash);
    FieldStr(f, HeaderKey::Boundary, h.boundary);
    FieldU32(f, HeaderKey::FlushFrames, h.flush_frames);
    FieldStr(f, HeaderKey::Det, h.det);
    if (h.pad_users != 0) {
        FieldU8(f, HeaderKey::PadUsers, h.pad_users);
    }
    if (h.has_save) {
        FieldU64(f, HeaderKey::SaveDigest, h.save_digest);
        FieldU32(f, HeaderKey::SaveFiles, h.save_files);
    }
    if (h.frame_flags != 0) {
        FieldU32(f, HeaderKey::FrameFlags, h.frame_flags);
    }
    std::vector<uint8_t> o;
    PutBytes(o, kMagic, 4);
    PutU16(o, kVersion);
    PutU16(o, 0);
    PutU32(o, uint32_t(f.size()));
    PutBytes(o, f.data(), f.size());
    PutU32(o, Crc32(f.data(), f.size()));
    return o;
}

// -------------------------------------------------------------------------------------------------- writer

Writer::~Writer() {
    std::lock_guard lk(m_);
    if (open_ && !finished_) {
        FlushLocked(); // the .part stays (no end record): reads back like a crash at this point
        out_.close();
    }
}

bool Writer::Open(const std::string& dir, const Header& h, const WriterOptions& o, std::string* err) {
    std::lock_guard lk(m_);
    if (open_) {
        return true;
    }
    opt_ = o;
    opt_.flush_frames = std::max<uint32_t>(opt_.flush_frames, 1);
    std::error_code ec;
    fs::create_directories(U8Path(dir), ec);
    dir_ = dir;
    final_ = dir + "/" + kFileName;
    part_ = final_ + ".part";
    out_.open(U8Path(part_), std::ios::binary | std::ios::trunc);
    if (!out_) {
        if (err != nullptr) {
            *err = "cannot create the replay file in the session folder";
        }
        return false;
    }
    Header hh = h;
    hh.flush_frames = opt_.flush_frames;
    const std::vector<uint8_t> head = EncodeHeader(hh);
    out_.write(reinterpret_cast<const char*>(head.data()), std::streamsize(head.size()));
    out_.flush();
    if (!out_) {
        if (err != nullptr) {
            *err = "cannot write the replay file";
        }
        out_.close();
        return false;
    }
    bytes_ = head.size();
    open_ = true;
    return true;
}

bool Writer::IsOpen() const {
    std::lock_guard lk(m_);
    return open_ && !finished_;
}

void Writer::PutRecord(RecordType t, const std::vector<uint8_t>& body) {
    blk_.push_back(uint8_t(t));
    PutVaru(blk_, body.size());
    PutBytes(blk_, body.data(), body.size());
}

void Writer::CloseFrames() {
    if (run_count_ == 0) {
        return;
    }
    std::vector<uint8_t> body;
    PutVaru(body, uint64_t(run_first_));
    PutVaru(body, run_count_);
    PutBytes(body, frames_.data(), frames_.size());
    PutRecord(RecordType::Frames, body);
    frames_.clear();
    run_count_ = 0;
    run_first_ = kNoFrame;
}

void Writer::FlushLocked() {
    if (!open_ || finished_) {
        return;
    }
    CloseFrames();
    if (blk_.empty()) {
        return;
    }
    std::vector<uint8_t> h;
    PutU32(h, kBlockSync);
    PutU32(h, seq_++);
    PutU32(h, uint32_t(blk_.size()));
    PutU32(h, uint32_t(blk_.size()));
    h.push_back(0); // codec: stored as is (the frame deltas are the compression)
    h.push_back(0);
    h.push_back(0);
    h.push_back(0);
    PutU32(h, Crc32(blk_.data(), blk_.size()));
    out_.write(reinterpret_cast<const char*>(h.data()), std::streamsize(h.size()));
    out_.write(reinterpret_cast<const char*>(blk_.data()), std::streamsize(blk_.size()));
    out_.flush(); // to the OS: a crash of the game after this keeps the block
    bytes_ += h.size() + blk_.size();
    blk_.clear();
    frames_in_block_ = 0;
    block_has_prev_ = false;
}

void Writer::AddFrame(const FrameRec& f) {
    std::lock_guard lk(m_);
    if (!open_ || finished_ || capped_ || f.frame < 0 || (last_ != kNoFrame && f.frame <= last_)) {
        return;
    }
    if (bytes_ + blk_.size() + frames_.size() >= opt_.max_bytes) {
        capped_ = true;
        CloseFrames();
        std::vector<uint8_t> body;
        PutVaru(body, uint64_t(f.frame));
        body.push_back(uint8_t(EventKind::Cap));
        PutStr(body, "replay size cap reached: no more frames recorded");
        PutRecord(RecordType::Event, body);
        FlushLocked();
        return;
    }
    if (run_count_ != 0 && f.frame != last_ + 1) {
        CloseFrames(); // a gap: the next frames record starts at this frame
    }
    if (run_count_ == 0) {
        run_first_ = f.frame;
    }
    const bool full = !block_has_prev_;
    uint8_t mask = 0;
    const size_t at = frames_.size();
    frames_.push_back(0);
    for (int p = 0; p < kPlayers; ++p) {
        if (full || !(f.in[size_t(p)] == prev_in_[size_t(p)])) {
            mask |= uint8_t(1u << p);
            uint8_t b[8];
            f.in[size_t(p)].ToBytes(b);
            PutBytes(frames_, b, 8);
        }
    }
    if (f.has_local) {
        if (full || !prev_has_local_ || !(f.local == prev_local_)) {
            mask |= kMaskLocal;
            uint8_t b[LocalRaw::kBytes];
            f.local.ToBytes(b);
            PutBytes(frames_, b, LocalRaw::kBytes);
        }
        prev_local_ = f.local;
    } else {
        mask |= kMaskNoLocal;
    }
    if (f.miss) {
        mask |= kMaskMiss;
    }
    if (f.predicting) {
        mask |= kMaskPredicting;
    }
    const uint8_t reader = f.reader == 0 ? 1 : f.reader == 1 ? 2 : f.reader < 0 ? 0 : 3;
    mask |= uint8_t(reader << 4);
    frames_[at] = mask;
    prev_in_[0] = f.in[0];
    prev_in_[1] = f.in[1];
    prev_has_local_ = f.has_local;
    block_has_prev_ = true;
    ++run_count_;
    last_ = f.frame;
    ++frames_total_;
    if (++frames_in_block_ >= opt_.flush_frames || blk_.size() + frames_.size() > (256u << 10)) {
        FlushLocked();
    }
}

void Writer::AddChecksum(const ChecksumRec& c) {
    std::lock_guard lk(m_);
    if (!open_ || finished_ || c.frame < 0) {
        return;
    }
    std::vector<uint8_t> body;
    PutVaru(body, uint64_t(c.frame));
    body.push_back(c.kind);
    PutU64(body, c.value);
    const size_t n = std::min<size_t>(c.parts.size(), Netcore::kMaxRegions);
    body.push_back(uint8_t(n));
    for (size_t i = 0; i < n; ++i) {
        PutU64(body, c.parts[i]);
    }
    PutRecord(RecordType::Checksum, body);
}

void Writer::AddRewind(const RewindRec& r) {
    std::lock_guard lk(m_);
    if (!open_ || finished_ || r.from < 0 || r.to < 0) {
        return;
    }
    std::vector<uint8_t> body;
    PutVaru(body, uint64_t(r.from));
    PutVaru(body, uint64_t(r.to));
    PutVaru(body, uint64_t(std::max(r.depth, 0)));
    body.push_back(r.cause);
    body.push_back(r.player);
    body.push_back(r.fields);
    PutVaru(body, r.wrong < 0 ? 0 : uint64_t(r.wrong) + 1);
    PutRecord(RecordType::Rewind, body);
}

void Writer::AddSeed(const SeedRec& s) {
    std::lock_guard lk(m_);
    if (!open_ || finished_ || s.frame < 0) {
        return;
    }
    std::vector<uint8_t> body;
    PutVaru(body, uint64_t(s.frame));
    body.push_back(s.item);
    PutVaru(body, s.bytes.size());
    PutBytes(body, s.bytes.data(), s.bytes.size());
    PutRecord(RecordType::Seed, body);
}

void Writer::AddEvent(const EventRec& e) {
    std::lock_guard lk(m_);
    if (!open_ || finished_) {
        return;
    }
    std::vector<uint8_t> body;
    PutVaru(body, uint64_t(std::max<Frame>(e.frame, 0)));
    body.push_back(e.kind);
    PutStr(body, e.text.size() > 1024 ? e.text.substr(0, 1024) : e.text);
    PutRecord(RecordType::Event, body);
}

void Writer::Flush() {
    std::lock_guard lk(m_);
    FlushLocked();
}

bool Writer::Finish(const EndRec& e, std::string* err) {
    std::lock_guard lk(m_);
    if (finished_) {
        return true;
    }
    if (!open_) {
        return false;
    }
    std::vector<uint8_t> body;
    PutVaru(body, uint64_t(std::max<Frame>(e.frame, 0)));
    body.push_back(e.code);
    PutStr(body, e.reason);
    PutStr(body, e.message.size() > 512 ? e.message.substr(0, 512) : e.message);
    PutRecord(RecordType::End, body);
    FlushLocked();
    out_.close();
    finished_ = true;
    std::error_code ec;
    fs::rename(U8Path(part_), U8Path(final_), ec);
    if (ec) {
        if (err != nullptr) {
            *err = "the replay stays as replay.jrp.part (rename failed)";
        }
        return false;
    }
    return true;
}

void Writer::Abandon() {
    std::lock_guard lk(m_);
    if (open_ && !finished_) {
        out_.close(); // pending (unflushed) records are lost, as in a crash
        finished_ = true;
    }
}

Frame Writer::LastFrame() const {
    std::lock_guard lk(m_);
    return last_;
}
uint64_t Writer::BytesWritten() const {
    std::lock_guard lk(m_);
    return bytes_;
}
uint64_t Writer::FramesWritten() const {
    std::lock_guard lk(m_);
    return frames_total_;
}
std::string Writer::PartPath() const {
    std::lock_guard lk(m_);
    return part_;
}
std::string Writer::FinalPath() const {
    std::lock_guard lk(m_);
    return final_;
}
bool Writer::Finished() const {
    std::lock_guard lk(m_);
    return finished_;
}

// -------------------------------------------------------------------------------------------------- reader

const FrameRec* Parsed::Find(Frame f) const {
    const auto it = std::lower_bound(frames.begin(), frames.end(), f,
                                     [](const FrameRec& r, Frame x) { return r.frame < x; });
    return it != frames.end() && it->frame == f ? &*it : nullptr;
}

namespace {

// One block's records into `out` (committed only when the whole block parses).
bool ParseBlock(const uint8_t* p, const uint8_t* end, Parsed& out) {
    Parsed tmp;
    Netcore::InputFrame prev{};
    LocalRaw prev_local{};
    bool have_prev = false;
    Cur c{p, end};
    while (c.ok && c.p < c.end) {
        const uint8_t type = c.U8();
        const uint64_t len = c.Varu();
        const uint8_t* body = c.Take(size_t(len));
        if (!c.ok) {
            return false;
        }
        Cur b{body, body + len};
        switch (static_cast<RecordType>(type)) {
        case RecordType::Frames: {
            const Frame first = b.FrameNo();
            const uint64_t count = b.Varu();
            if (!b.ok || count > uint64_t(len)) {
                return false;
            }
            for (uint64_t i = 0; i < count; ++i) {
                FrameRec r;
                r.frame = Frame(uint64_t(first) + i);
                const uint8_t mask = b.U8();
                for (int pl = 0; pl < kPlayers; ++pl) {
                    if (mask & (1u << pl)) {
                        const uint8_t* q = b.Take(8);
                        if (q == nullptr) {
                            return false;
                        }
                        prev[size_t(pl)] = Input8::FromBytes(q);
                    } else if (!have_prev) {
                        return false; // a delta without a base: damaged
                    }
                    r.in[size_t(pl)] = prev[size_t(pl)];
                }
                if (mask & kMaskLocal) {
                    const uint8_t* q = b.Take(LocalRaw::kBytes);
                    if (q == nullptr) {
                        return false;
                    }
                    prev_local = LocalRaw::FromBytes(q);
                }
                r.has_local = (mask & kMaskNoLocal) == 0;
                r.local = r.has_local ? prev_local : LocalRaw{};
                r.miss = (mask & kMaskMiss) != 0;
                r.predicting = (mask & kMaskPredicting) != 0;
                const int rd = (mask >> 4) & 3;
                r.reader = int8_t(rd == 0 ? -1 : rd == 3 ? 2 : rd - 1);
                have_prev = true;
                if (!b.ok) {
                    return false;
                }
                tmp.frames.push_back(r);
            }
            break;
        }
        case RecordType::Checksum: {
            ChecksumRec r;
            r.frame = b.FrameNo();
            r.kind = b.U8();
            r.value = b.U64();
            const uint8_t n = b.U8();
            if (n > Netcore::kMaxRegions) {
                return false;
            }
            for (uint8_t i = 0; i < n; ++i) {
                r.parts.push_back(b.U64());
            }
            if (!b.ok) {
                return false;
            }
            tmp.checksums.push_back(std::move(r));
            break;
        }
        case RecordType::Rewind: {
            RewindRec r;
            r.from = b.FrameNo();
            r.to = b.FrameNo();
            r.depth = int(std::min<uint64_t>(b.Varu(), 1u << 20));
            r.cause = b.U8();
            r.player = b.U8();
            r.fields = b.U8();
            if (b.ok && b.p < b.end) {
                const uint64_t w = b.Varu();
                r.wrong = w == 0 || w > uint64_t(Netcore::kFrameMax) ? kNoFrame : Frame(w - 1);
            }
            if (!b.ok) {
                return false;
            }
            tmp.rewinds.push_back(r);
            break;
        }
        case RecordType::Seed: {
            SeedRec r;
            r.frame = b.FrameNo();
            r.item = b.U8();
            const uint64_t n = b.Varu();
            const uint8_t* q = b.Take(size_t(std::min<uint64_t>(n, len)));
            if (!b.ok || q == nullptr || n > len) {
                return false;
            }
            r.bytes.assign(q, q + n);
            tmp.seeds.push_back(std::move(r));
            break;
        }
        case RecordType::Event: {
            EventRec r;
            r.frame = b.FrameNo();
            r.kind = b.U8();
            r.text = b.Str();
            if (!b.ok) {
                return false;
            }
            tmp.events.push_back(std::move(r));
            break;
        }
        case RecordType::End: {
            EndRec r;
            r.frame = b.FrameNo();
            r.code = b.U8();
            r.reason = b.Str();
            r.message = b.Str();
            if (!b.ok) {
                return false;
            }
            tmp.end = std::move(r);
            break;
        }
        default:
            break; // a newer writer's record: skipped by its length
        }
    }
    if (!c.ok) {
        return false;
    }
    const auto append = [](auto& dst, auto& src) {
        dst.insert(dst.end(), std::make_move_iterator(src.begin()), std::make_move_iterator(src.end()));
    };
    for (FrameRec& r : tmp.frames) {
        if (out.frames.empty() || r.frame > out.frames.back().frame) {
            out.frames.push_back(r);
        }
    }
    append(out.checksums, tmp.checksums);
    append(out.rewinds, tmp.rewinds);
    append(out.seeds, tmp.seeds);
    append(out.events, tmp.events);
    if (tmp.end) {
        out.end = std::move(tmp.end);
    }
    return true;
}

size_t FindSync(const uint8_t* data, size_t size, size_t from) {
    for (size_t i = from; i + 4 <= size; ++i) {
        if (GetU32(data + i) == kBlockSync) {
            return i;
        }
    }
    return size;
}

} // namespace

bool Parse(std::span<const uint8_t> data, Parsed& out, std::string* err) {
    out = Parsed{};
    const auto fail = [&](const char* why) {
        if (err != nullptr) {
            *err = why;
        }
        return false;
    };
    const uint8_t* d = data.data();
    const size_t size = data.size();
    if (size < 16 || std::memcmp(d, kMagic, 4) != 0) {
        return fail("not a J-Stars replay (bad magic)");
    }
    const uint16_t version = uint16_t(d[4] | (d[5] << 8));
    if (version == 0 || version > kVersion) {
        return fail("replay version not supported by this build");
    }
    const uint32_t hlen = GetU32(d + 8);
    if (hlen > kMaxHeaderBytes || size_t(12) + hlen + 4 > size) {
        return fail("replay header cut short");
    }
    if (Crc32(d + 12, hlen) != GetU32(d + 12 + hlen)) {
        return fail("replay header damaged (checksum)");
    }
    if (!ParseHeaderFields(d + 12, d + 12 + hlen, out.header)) {
        return fail("replay header damaged (fields)");
    }
    out.header.version = version;
    size_t pos = 12 + hlen + 4;
    bool have_seq = false;
    uint32_t last_seq = 0;
    while (pos < size) {
        if (size - pos < kBlockHeaderBytes) {
            out.truncated = true;
            out.bytes_skipped += size - pos;
            break;
        }
        if (GetU32(d + pos) != kBlockSync) {
            const size_t next = FindSync(d, size, pos + 1);
            out.bytes_skipped += next - pos;
            pos = next;
            continue;
        }
        const uint32_t seq = GetU32(d + pos + 4);
        const uint32_t raw_len = GetU32(d + pos + 8);
        const uint32_t stored = GetU32(d + pos + 12);
        const uint8_t codec = d[pos + 16];
        const uint32_t crc = GetU32(d + pos + 20);
        const bool sane = stored <= kMaxBlockBytes && raw_len == stored && codec == 0;
        if (sane && stored > size - pos - kBlockHeaderBytes) {
            // Longer than the file: a torn tail, unless another block follows (then this header is damaged).
            const size_t next = FindSync(d, size, pos + 4);
            if (next >= size) {
                out.truncated = true;
                out.bytes_skipped += size - pos;
                break;
            }
            ++out.blocks_bad;
            out.bytes_skipped += next - pos;
            pos = next;
            continue;
        }
        const uint8_t* body = d + pos + kBlockHeaderBytes;
        if (!sane || Crc32(body, stored) != crc || !ParseBlock(body, body + stored, out)) {
            ++out.blocks_bad;
            const size_t next = FindSync(d, size, pos + 4);
            out.bytes_skipped += next - pos;
            pos = next;
            continue;
        }
        if (have_seq && seq != last_seq + 1) {
            ++out.seq_gaps;
        }
        have_seq = true;
        last_seq = seq;
        ++out.blocks_ok;
        pos += kBlockHeaderBytes + stored;
    }
    Frame expect = 0;
    for (const FrameRec& r : out.frames) {
        if (r.frame > expect) {
            out.frame_gaps.emplace_back(expect, r.frame - 1);
        }
        expect = r.frame + 1;
    }
    std::stable_sort(out.checksums.begin(), out.checksums.end(),
                     [](const ChecksumRec& a, const ChecksumRec& b) { return a.frame < b.frame; });
    return true;
}

bool ReadFile(const std::string& path, Parsed& out, std::string* err) {
    std::ifstream in(U8Path(path), std::ios::binary);
    if (!in) {
        if (err != nullptr) {
            *err = "cannot open the replay file";
        }
        return false;
    }
    const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return Parse(bytes, out, err);
}

// ---------------------------------------------------------------------------------------------------- feed

Feed::Feed(const Parsed& p, CheckKind kind) : p_(p), kind_(kind) {
    for (const ChecksumRec& c : p.checksums) {
        if (c.kind == uint8_t(kind) && (checks_.empty() || checks_.back().first != c.frame)) {
            checks_.emplace_back(c.frame, &c);
        }
    }
    if ((p.header.frame_flags & kFrameFlagPredicting) == 0) {
        // Older files: the resim phase changes as phase events (resim_link.cpp PhaseStep, written at the boundary
        // after the frame of the event ran): "prediction on (window N)", "prediction off: <why>" (still predicted
        // while the predicted frames drain), "every frame confirmed; lockstep".
        for (const EventRec& e : p.events) {
            if (e.kind != uint8_t(EventKind::Phase)) {
                continue;
            }
            if (e.text.rfind("prediction on", 0) == 0) {
                phases_.emplace_back(e.frame, true);
            } else if (e.text.find("lockstep") != std::string::npos) {
                phases_.emplace_back(e.frame, false);
            }
        }
        std::stable_sort(phases_.begin(), phases_.end(),
                         [](const auto& a, const auto& b) { return a.first < b.first; });
    }
}

bool Feed::PredictingAt(Frame f) const {
    if ((p_.header.frame_flags & kFrameFlagPredicting) != 0) {
        const FrameRec* r = p_.Find(f);
        return r != nullptr && r->predicting;
    }
    bool on = false;
    for (const auto& [at, state] : phases_) {
        if (at >= f) {
            break;
        }
        on = state;
    }
    return on;
}

int Feed::ReaderOf(Frame f) const {
    const FrameRec* r = p_.Find(f);
    return r != nullptr ? r->reader : -1;
}

bool Feed::CompareReader(Frame f, int reader) {
    const int want = ReaderOf(f);
    if (want < 0 || want > 1 || reader < 0) {
        return true;
    }
    const int got = reader > 1 ? 2 : reader;
    ++readers_compared_;
    if (want == got) {
        return true;
    }
    ++reader_mismatches_;
    if (first_reader_frame_ == kNoFrame) {
        first_reader_frame_ = f;
        first_reader_expected_ = want;
        first_reader_actual_ = got;
    }
    return false;
}

bool Feed::Next(Frame& f, Netcore::InputFrame& in) {
    if (stop_ != Stop::No) {
        return false;
    }
    if (next_ >= p_.frames.size()) {
        stop_ = Stop::End;
        return false;
    }
    const FrameRec& r = p_.frames[next_];
    if (r.frame != played_) {
        stop_ = Stop::Gap; // frames missing here (a damaged block): later frames can't be reached from boot
        return false;
    }
    f = r.frame;
    in = r.in;
    ++next_;
    ++played_;
    return true;
}

bool Feed::NextRequests(std::vector<Netcore::Request>& out) {
    out.clear();
    Frame f = kNoFrame;
    Netcore::InputFrame in{};
    if (!Next(f, in)) {
        return false;
    }
    Netcore::Request a;
    a.kind = Netcore::RequestKind::Advance;
    a.frame = f;
    a.num_players = uint8_t(kPlayers);
    a.inputs = in;
    out.push_back(a);
    if (Expects(f)) {
        Netcore::Request c;
        c.kind = Netcore::RequestKind::Checksum;
        c.frame = f;
        c.num_players = uint8_t(kPlayers);
        out.push_back(c);
    }
    return true;
}

bool Feed::InputsOf(Frame f, Netcore::InputFrame& in) const {
    const FrameRec* r = p_.Find(f);
    if (r == nullptr) {
        return false;
    }
    in = r->in;
    return true;
}

bool Feed::Expects(Frame f) const {
    return std::binary_search(checks_.begin(), checks_.end(), std::make_pair(f, static_cast<const ChecksumRec*>(nullptr)),
                              [](const auto& a, const auto& b) { return a.first < b.first; });
}

bool Feed::Compare(Frame f, uint64_t value, std::span<const uint64_t> parts) {
    const auto it = std::lower_bound(checks_.begin(), checks_.end(), f,
                                     [](const auto& a, Frame x) { return a.first < x; });
    if (it == checks_.end() || it->first != f) {
        return true;
    }
    ++compared_;
    const ChecksumRec& want = *it->second;
    if (want.value == value) {
        return true;
    }
    ++mismatches_;
    if (first_mismatch_ == kNoFrame) {
        first_mismatch_ = f;
        first_expected_ = want.value;
        first_actual_ = value;
        const size_t n = std::min(want.parts.size(), parts.size());
        for (size_t i = 0; i < n; ++i) {
            if (want.parts[i] != parts[i]) {
                first_part_ = int(i);
                break;
            }
        }
    }
    return false;
}

std::vector<const SeedRec*> Feed::SeedsAt(Frame f) const {
    std::vector<const SeedRec*> out;
    for (const SeedRec& s : p_.seeds) {
        if (s.frame == f) {
            out.push_back(&s);
        }
    }
    return out;
}

Frame Feed::LastFrame() const {
    return p_.frames.empty() ? kNoFrame : p_.frames.back().frame;
}

// ------------------------------------------------------------------------------------------------ switches

bool RecordedKey(const std::string& name) {
    // JSTARS_LATE_INPUT (when the pad is sampled: samples per read) and JSTARS_LOWLAT_EARLY (when frames are
    // presented: flip timing the game can see) are player switches, but they change what the game observes.
    if (name == "JSTARS_MODE" || name == "JSTARS_FIGHTSTATE" || name == "JSTARS_LATE_INPUT" ||
        name == "JSTARS_LOWLAT_EARLY") {
        return true;
    }
    static constexpr std::string_view kPrefix = "JSTARS_NETPLAY_";
    if (name.rfind(kPrefix, 0) != 0) {
        return false;
    }
    const std::string_view rest = std::string_view(name).substr(kPrefix.size());
    static constexpr std::string_view kSkip[] = {"HOST_IP", "BIND_IP", "SESSION", "CODE_FILE", "ONLINE", "TRACE",
                                                 "SOUNDLOG", "AUDIO_DUMP", "RESIM_ITEMLOG", "END_EXIT_S"};
    for (const auto s : kSkip) {
        if (rest == s) {
            return false;
        }
    }
    return rest.rfind("TEST_", 0) != 0;
}

namespace {
bool LooksLikePath(const std::string& v) {
    if (v.rfind("builtin:", 0) == 0) {
        return false;
    }
    return v.find('/') != std::string::npos || v.find('\\') != std::string::npos || v.find(':') != std::string::npos;
}
} // namespace

EnvList CaptureEnv(const EnvList& all, bool netplay) {
    EnvList out;
    for (const auto& [k, v] : all) {
        if (!RecordedKey(k) || v.empty()) {
            continue;
        }
        out.emplace_back(k, LooksLikePath(v) ? std::string("<path>") : v.substr(0, 120));
    }
    if (!netplay) {
        // Offline: none of the netplay-only switches ran. Under the replay's netplay code path they must stay off.
        static constexpr const char* kOff[] = {
            "JSTARS_NETPLAY_DET_WALL",  "JSTARS_NETPLAY_FIXED_LAYOUT", "JSTARS_NETPLAY_DET_MOVIE",
            "JSTARS_NETPLAY_DET_VOICE", "JSTARS_NETPLAY_DET_CRI",      "JSTARS_NETPLAY_DET_AUDIO",
            "JSTARS_NETPLAY_LOAD_SYNC", "JSTARS_NETPLAY_DET_TIME",     "JSTARS_NETPLAY_STATE_SYNC",
            "JSTARS_NETPLAY_WINDOW"};
        for (const char* k : kOff) {
            const auto it = std::find_if(out.begin(), out.end(), [&](const auto& kv) { return kv.first == k; });
            if (it != out.end()) {
                it->second = "0";
            } else {
                out.emplace_back(k, "0");
            }
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

EnvList PlanReplayEnv(const Header& h, const EnvList& current, int pad_users) {
    EnvList plan;
    for (const auto& [k, v] : current) {
        // The player switches (pad sampling, present timing) are set when recorded and otherwise left as they are
        // (files of the first builds did not record them).
        if (!RecordedKey(k) || k == "JSTARS_LATE_INPUT" || k == "JSTARS_LOWLAT_EARLY") {
            continue;
        }
        const bool named = std::any_of(h.env.begin(), h.env.end(), [&](const auto& kv) { return kv.first == k; });
        if (!named) {
            plan.emplace_back(k, std::string());
        }
    }
    for (const auto& [k, v] : h.env) {
        if (RecordedKey(k) && v != "<path>" && !v.empty()) {
            plan.emplace_back(k, v);
        }
    }
    if (pad_users > 0) {
        plan.emplace_back("JSTARS_PAD_USERS", std::to_string(std::min(pad_users, 4)));
    }
    plan.emplace_back("JSTARS_NETPLAY", "replay");
    return plan;
}

int PadUsersFor(const Parsed& p) {
    if (p.header.pad_users != 0) {
        return p.header.pad_users;
    }
    int top = -1;
    for (const FrameRec& r : p.frames) {
        if (r.reader == 0 || r.reader == 1) {
            top = std::max<int>(top, r.reader);
            if (top == 1) {
                break;
            }
        }
    }
    return top + 1;
}

namespace {
constexpr uint64_t kFnvBasis = 0xcbf29ce484222325ull, kFnvPrime = 0x100000001b3ull;
void Fnv(uint64_t& h, const void* p, size_t n) {
    const auto* b = static_cast<const uint8_t*>(p);
    for (size_t i = 0; i < n; ++i) {
        h = (h ^ b[i]) * kFnvPrime;
    }
}
} // namespace

SaveDigestInfo DigestSaves(const std::string& home_dir, const std::string& title, uint64_t max_bytes) {
    SaveDigestInfo out;
    std::error_code ec;
    const fs::path home = U8Path(home_dir);
    if (home_dir.empty() || !fs::is_directory(home, ec)) {
        return out;
    }
    // (relative path "<user>/<file under the title folder>" in generic form, absolute path)
    std::vector<std::pair<std::string, fs::path>> files;
    for (const auto& user : fs::directory_iterator(home, ec)) {
        std::error_code e2;
        if (!user.is_directory(e2)) {
            continue;
        }
        const fs::path root = user.path() / "savedata" / U8Path(title);
        if (!fs::is_directory(root, e2)) {
            continue;
        }
        for (auto it = fs::recursive_directory_iterator(root, e2); !e2 && it != fs::recursive_directory_iterator();
             it.increment(e2)) {
            std::error_code e3;
            if (!it->is_regular_file(e3)) {
                continue;
            }
            const std::u8string rel =
                (user.path().filename() / it->path().lexically_relative(root)).generic_u8string();
            files.emplace_back(std::string(rel.begin(), rel.end()), it->path());
        }
    }
    std::sort(files.begin(), files.end());
    uint64_t h = kFnvBasis, read = 0;
    std::vector<char> buf(1 << 16);
    for (const auto& [rel, path] : files) {
        std::error_code e2;
        const uint64_t size = fs::file_size(path, e2);
        Fnv(h, rel.data(), rel.size());
        const uint8_t zero = 0;
        Fnv(h, &zero, 1);
        Fnv(h, &size, sizeof size);
        ++out.files;
        out.bytes += e2 ? 0 : size;
        if (e2 || read >= max_bytes) {
            continue;
        }
        std::ifstream in(path, std::ios::binary);
        while (in && read < max_bytes) {
            in.read(buf.data(), std::streamsize(std::min<uint64_t>(buf.size(), max_bytes - read)));
            const std::streamsize got = in.gcount();
            if (got <= 0) {
                break;
            }
            Fnv(h, buf.data(), size_t(got));
            read += uint64_t(got);
        }
    }
    out.digest = out.files == 0 ? 0 : h;
    return out;
}

std::string EnvText(const EnvList& e) {
    std::string s;
    for (const auto& [k, v] : e) {
        s += k;
        s += '=';
        s += v;
        s += '\n';
    }
    return s;
}

EnvList ParseEnvText(const std::string& text) {
    EnvList out;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t nl = text.find('\n', pos);
        if (nl == std::string::npos) {
            nl = text.size();
        }
        const std::string line = text.substr(pos, nl - pos);
        const size_t eq = line.find('=');
        if (eq != std::string::npos && eq > 0) {
            out.emplace_back(line.substr(0, eq), line.substr(eq + 1));
        }
        pos = nl + 1;
    }
    return out;
}

std::string Hex16(uint64_t v) {
    char b[24];
    std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(v));
    return b;
}

std::string SessionDir(const std::string& override_dir, const std::string& user_dir, uint64_t session_id,
                       const std::string& side) {
    if (!override_dir.empty()) {
        return override_dir;
    }
    std::string base = user_dir;
    while (!base.empty() && (base.back() == '/' || base.back() == '\\')) {
        base.pop_back();
    }
    return base + "/jstars/sessions/" + Hex16(session_id) + "-" + (side.empty() ? std::string("local") : side);
}

namespace {
std::string Esc(const std::string& s) {
    std::string o;
    for (const char c : s) {
        if (c == '"' || c == '\\') {
            o += '\\';
            o += c;
        } else if (static_cast<unsigned char>(c) < 0x20) {
            char b[8];
            std::snprintf(b, sizeof b, "\\u%04x", unsigned(static_cast<unsigned char>(c)));
            o += b;
        } else {
            o += c;
        }
    }
    return o;
}
} // namespace

std::string ResultJson(const Parsed& p, const Feed& f, const ResultFacts& r) {
    const Header& h = p.header;
    std::string j = "{\n";
    const auto str = [&](const char* k, const std::string& v, bool last = false) {
        j += std::string("  \"") + k + "\": \"" + Esc(v) + "\"" + (last ? "\n" : ",\n");
    };
    const auto num = [&](const char* k, long long v) { j += std::string("  \"") + k + "\": " + std::to_string(v) + ",\n"; };
    str("file", r.file);
    str("status", r.status);
    str("session_id", Hex16(h.session_id));
    str("side", h.side);
    str("build", h.build_label);
    str("mode", h.mode);
    num("window", h.window);
    num("netplay", h.netplay);
    num("frames_recorded", static_cast<long long>(p.frames.size()));
    num("last_recorded_frame", p.frames.empty() ? -1 : p.frames.back().frame);
    num("frames_run", static_cast<long long>(r.frames_run));
    num("checksums_expected", f.Expected());
    num("checksums_compared", f.Compared());
    num("mismatches", f.Mismatches());
    num("first_mismatch_frame", f.FirstMismatch());
    num("first_mismatch_part", f.FirstMismatchPart());
    str("first_mismatch_items", r.first_parts);
    str("first_expected", f.FirstMismatch() == kNoFrame ? std::string() : Hex16(f.FirstExpected()));
    str("first_actual", f.FirstMismatch() == kNoFrame ? std::string() : Hex16(f.FirstActual()));
    num("rewinds_recorded", static_cast<long long>(p.rewinds.size()));
    num("blocks_ok", p.blocks_ok);
    num("blocks_damaged", p.blocks_bad);
    num("frame_gaps", static_cast<long long>(p.frame_gaps.size()));
    num("truncated", p.truncated ? 1 : 0);
    str("recorded_end", p.end ? p.end->reason : std::string("(none: the recording was cut off)"));
    num("readers_compared", f.ReadersCompared());
    num("reader_mismatches", f.ReaderMismatches());
    num("first_reader_mismatch_frame", f.FirstReaderMismatch());
    num("first_reader_expected", f.FirstReaderExpected());
    num("first_reader_actual", f.FirstReaderActual());
    num("pad_users_recorded", h.pad_users != 0 ? h.pad_users : PadUsersFor(p));
    str("save_check", r.save_check.empty() ? std::string("not checked") : r.save_check);
    str("users_check", r.users_check.empty() ? std::string("not checked") : r.users_check);
    str("det_check", r.det_check.empty() ? std::string("not checked") : r.det_check);
    str("note", r.note, true);
    j += "}\n";
    return j;
}

} // namespace JStars::Net::Replay
