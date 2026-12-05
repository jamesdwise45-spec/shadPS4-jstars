// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "match_files.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>

#include "jstars/netplay/match_report.h"

namespace JStars::Net::MatchFiles {

namespace fs = std::filesystem;

namespace {

fs::path U8Path(const std::string& s) {
    return fs::path(std::u8string(s.begin(), s.end()));
}

std::string Hex16(uint64_t v) {
    char b[24];
    std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(v));
    return b;
}

const char* RoleName(Role r) {
    return r == Role::Host ? "host" : "join";
}

std::string GameVersionText(uint32_t v) {
    char b[24];
    std::snprintf(b, sizeof b, "v%u.%02u", v / 100, v % 100);
    return b;
}

// Writes "<p>.part", then renames it to p: a process killed mid-write leaves at most a .part file, never a cut-short
// file under the real name.
bool WriteBytes(const fs::path& p, const void* data, size_t n) {
    fs::path part = p;
    part += ".part";
    {
        std::ofstream out(part, std::ios::binary | std::ios::trunc);
        if (!out) {
            return false;
        }
        out.write(static_cast<const char*>(data), static_cast<std::streamsize>(n));
        out.flush();
        if (!out) {
            out.close();
            std::error_code ec;
            fs::remove(part, ec);
            return false;
        }
    }
    std::error_code ec;
    fs::rename(part, p, ec);
    if (ec) {
        fs::remove(part, ec);
        return false;
    }
    return true;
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

} // namespace

std::string JsonEscape(const std::string& s) {
    std::string o;
    o.reserve(s.size() + 8);
    for (const char c : s) {
        switch (c) {
        case '"':
            o += "\\\"";
            break;
        case '\\':
            o += "\\\\";
            break;
        case '\n':
            o += "\\n";
            break;
        case '\r':
            o += "\\r";
            break;
        case '\t':
            o += "\\t";
            break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) {
                char b[8];
                std::snprintf(b, sizeof b, "\\u%04x", static_cast<unsigned>(static_cast<unsigned char>(c)));
                o += b;
            } else {
                o += c;
            }
        }
    }
    return o;
}

void Recorder::Begin(const Facts& f) {
    facts_ = f;
    facts_.players = std::clamp(f.players, 1, Netcore::kMaxPlayers);
    begun_ = true;
}

void Recorder::Input(Netcore::Frame frame, const Netcore::InputFrame& in) {
    if (frame < 0 || (last_input_ != Netcore::kNoFrame && frame <= last_input_)) {
        return;
    }
    last_input_ = frame;
    inputs_.emplace_back(frame, in);
    while (inputs_.size() > kMaxInputFrames) {
        inputs_.pop_front();
    }
}

void Recorder::Checksum(Netcore::Frame frame, uint64_t value, const uint64_t* regions, int count) {
    if (frame < 0 || (last_cs_ != Netcore::kNoFrame && frame <= last_cs_)) {
        return;
    }
    last_cs_ = frame;
    Check c;
    c.frame = frame;
    c.value = value;
    c.count = regions != nullptr ? std::clamp(count, 0, Netcore::kMaxRegions) : 0;
    for (int i = 0; i < c.count; ++i) {
        c.regions[i] = regions[i];
    }
    checks_.push_back(c);
    while (checks_.size() > kMaxChecksums) {
        checks_.pop_front();
    }
}

void Recorder::SetItemRing(size_t frames) {
    item_cap_ = std::min(frames, kMaxItemFrames);
    while (items_.size() > item_cap_) {
        items_.pop_front();
    }
}

void Recorder::Resim(Netcore::Frame from, uint32_t depth) {
    if (from < 0 || depth == 0) {
        return;
    }
    ++resim_total_;
    resims_.emplace_back(from, depth);
    while (resims_.size() > kMaxResims) {
        resims_.pop_front();
    }
}

void Recorder::Items(Netcore::Frame frame, const uint64_t* hashes, size_t count) {
    if (item_cap_ == 0 || frame < 0 || hashes == nullptr) {
        return;
    }
    count = std::min(count, kMaxItems);
    if (!items_.empty() && frame <= items_.back().first) {
        // a re-run (after a rewind): replace the frame's row; older than the ring: nothing to keep
        for (auto it = items_.rbegin(); it != items_.rend(); ++it) {
            if (it->first == frame) {
                it->second.assign(hashes, hashes + count);
                return;
            }
            if (it->first < frame) {
                break;
            }
        }
        return;
    }
    items_.emplace_back(frame, std::vector<uint64_t>(hashes, hashes + count));
    while (items_.size() > item_cap_) {
        items_.pop_front();
    }
}

std::string Recorder::FightItemsCsv(const std::vector<std::string>& names) const {
    size_t cols = 0;
    for (const auto& [f, h] : items_) {
        cols = std::max(cols, h.size());
    }
    std::string o = "frame";
    for (size_t i = 0; i < cols; ++i) {
        std::string n = i < names.size() && !names[i].empty() ? names[i] : "item" + std::to_string(i);
        for (char& c : n) {
            if (c == ',' || c == '\n' || c == '\r' || c == '"') {
                c = '_';
            }
        }
        o += "," + n;
    }
    o += "\n";
    for (const auto& [f, h] : items_) {
        o += std::to_string(f);
        for (size_t i = 0; i < cols; ++i) {
            o += "," + (i < h.size() ? Hex16(h[i]) : std::string());
        }
        o += "\n";
    }
    return o;
}

void Recorder::Handshake(const HandshakeInfo& local, const HandshakeInfo* remote, const std::string& verdict) {
    handshake_.clear();
    const auto describe = [](const char* who, const HandshakeInfo& i) {
        char b[256];
        std::snprintf(b, sizeof b,
                      "%s: role=%s netcore=%u build=%s build_word=%016llx game=%s input_delay=%u cpu_math=%016llx "
                      "mxcsr=%08x config_digest=%016llx",
                      who, RoleName(i.role), unsigned(i.core_protocol),
                      i.build_label.empty() ? "-" : i.build_label.c_str(),
                      static_cast<unsigned long long>(i.build_id), GameVersionText(i.game_version).c_str(),
                      unsigned(i.input_delay), static_cast<unsigned long long>(i.determinism_digest), i.mxcsr,
                      static_cast<unsigned long long>(i.config_digest));
        std::vector<std::string> out{b};
        out.push_back(std::string(who) + " config: " + (i.config_text.empty() ? "(not sent)" : i.config_text));
        out.push_back(std::string(who) + " eboot hash: " +
                      (EbootKnown(i.eboot_sha256) ? "computed (not written here)" : "unknown (could not be computed)"));
        return out;
    };
    for (auto& l : describe("this PC", local)) {
        handshake_.push_back(std::move(l));
    }
    if (remote != nullptr) {
        for (auto& l : describe("other PC", *remote)) {
            handshake_.push_back(std::move(l));
        }
        handshake_.push_back(std::string("eboot: ") +
                             (!EbootKnown(local.eboot_sha256) || !EbootKnown(remote->eboot_sha256)
                                  ? "check skipped (hash unknown on one PC)"
                              : local.eboot_sha256 == remote->eboot_sha256 ? "same game files"
                                                                           : "game files differ"));
    } else {
        handshake_.push_back("other PC: no answer");
    }
    handshake_.push_back("verdict: " + (verdict.empty() ? std::string("agreed") : verdict));
}

void Recorder::Note(const std::string& line) {
    if (notes_.size() < 64) {
        notes_.push_back(line);
    }
}

void Recorder::Total(const std::string& name, const std::string& value) {
    for (auto& kv : totals_) {
        if (kv.first == name) {
            kv.second = value;
            return;
        }
    }
    totals_.emplace_back(name, value);
}

std::string Recorder::NetplayJson(const EndFacts& end) const {
    std::string j = "{\n";
    const auto str = [&](const char* k, const std::string& v, bool comma = true) {
        j += "  \"" + std::string(k) + "\": \"" + JsonEscape(v) + "\"" + (comma ? ",\n" : "\n");
    };
    const auto num = [&](const char* k, long long v) { j += "  \"" + std::string(k) + "\": " + std::to_string(v) + ",\n"; };
    str("format", "jstars-netplay 1");
    str("session_id", Hex16(facts_.session_id));
    str("side", facts_.side);
    str("build", facts_.build);
    str("mode", facts_.mode);
    str("config", facts_.config_text);
    num("window", facts_.window);
    num("players", facts_.players);
    j += "  \"end\": {\n";
    j += "    \"kind\": \"" + JsonEscape(end.kind.empty() ? std::string("still running") : end.kind) + "\",\n";
    j += "    \"message\": \"" + JsonEscape(Netplay::MatchReport::sanitize(end.message)) + "\",\n";
    j += "    \"frame\": " + std::to_string(end.frame) + ",\n";
    j += "    \"by_peer\": " + std::string(end.by_peer ? "true" : "false") + ",\n";
    j += "    \"first_part\": " + std::to_string(end.part) + ",\n";
    j += "    \"first_part_items\": \"" + JsonEscape(end.part_names) + "\",\n";
    j += "    \"local_value\": \"" + Hex16(end.local_value) + "\",\n";
    j += "    \"remote_value\": \"" + Hex16(end.remote_value) + "\",\n";
    j += "    \"local_part_value\": \"" + Hex16(end.local_part) + "\",\n";
    j += "    \"remote_part_value\": \"" + Hex16(end.remote_part) + "\"\n";
    j += "  },\n";
    num("inputs_recorded", static_cast<long long>(inputs_.size()));
    num("last_input_frame", last_input_);
    num("checksums_recorded", static_cast<long long>(checks_.size()));
    num("last_checksum_frame", last_cs_);
    j += "  \"totals\": {";
    for (size_t i = 0; i < totals_.size(); ++i) {
        j += (i == 0 ? "\n" : ",\n");
        j += "    \"" + JsonEscape(totals_[i].first) + "\": \"" + JsonEscape(totals_[i].second) + "\"";
    }
    j += totals_.empty() ? "}\n" : "\n  }\n";
    j += "}\n";
    return j;
}

std::string Recorder::ChecksumsCsv() const {
    std::string o = "frame,checksum";
    for (int i = 0; i < Netcore::kMaxRegions; ++i) {
        o += ",r" + std::to_string(i);
    }
    o += "\n";
    char b[32];
    for (const Check& c : checks_) {
        o += std::to_string(c.frame) + "," + Hex16(c.value);
        for (int i = 0; i < Netcore::kMaxRegions; ++i) {
            if (i < c.count) {
                std::snprintf(b, sizeof b, ",%016llx", static_cast<unsigned long long>(c.regions[i]));
                o += b;
            } else {
                o += ",";
            }
        }
        o += "\n";
    }
    return o;
}

std::vector<uint8_t> Recorder::InputsBin() const {
    std::vector<uint8_t> o;
    const int players = facts_.players;
    o.reserve(12 + inputs_.size() * size_t(4 + 8 * players));
    o.insert(o.end(), {'J', 'S', 'I', 'N'});
    PutU16(o, 1);
    o.push_back(uint8_t(players));
    o.push_back(8);
    PutU32(o, static_cast<uint32_t>(inputs_.size()));
    uint8_t b[8];
    for (const auto& [frame, in] : inputs_) {
        PutU32(o, static_cast<uint32_t>(frame));
        for (int p = 0; p < players; ++p) {
            in[size_t(p)].ToBytes(b);
            o.insert(o.end(), b, b + 8);
        }
    }
    return o;
}

std::string Recorder::HandshakeLog() const {
    std::string o = "# J-Stars Victory VS+ PC netplay handshake (session " + Hex16(facts_.session_id) + ", side " +
                    facts_.side + ")\n";
    if (handshake_.empty()) {
        o += "(no handshake)\n";
    }
    for (const auto& l : handshake_) {
        o += l + "\n";
    }
    return o;
}

std::string Recorder::ReportText(const EndFacts& end, int year, int month, int day, int hour, int min,
                                 int sec) const {
    namespace MR = Netplay::MatchReport;
    MR::Report rep;
    rep.set_build(facts_.build);
    rep.add_machine_redactions();
    // the config words as settings
    size_t i = 0;
    const std::string& t = facts_.config_text;
    while (i < t.size()) {
        size_t j = t.find(' ', i);
        if (j == std::string::npos) {
            j = t.size();
        }
        const std::string w = t.substr(i, j - i);
        const size_t eq = w.find('=');
        if (eq != std::string::npos && eq > 0) {
            rep.add_setting(w.substr(0, eq), w.substr(eq + 1));
        }
        i = j + 1;
    }
    MR::SessionFacts sf;
    sf.local_slot = facts_.side == "host" ? 0 : 1;
    sf.players = facts_.players;
    sf.link = "direct";
    rep.set_session(sf);
    std::string why = end.kind.empty() ? std::string("still running when the game closed") : end.message;
    if (end.frame >= 0 && end.kind == "desync") {
        why += " (first differing frame " + std::to_string(end.frame) + ")";
    }
    rep.set_end_reason(why);
    rep.note("session_id: " + Hex16(facts_.session_id));
    rep.note("side: " + facts_.side);
    rep.note("end_kind: " + (end.kind.empty() ? std::string("still running") : end.kind));
    if (end.part >= 0) {
        rep.note("first differing part: " + std::to_string(end.part) + " (" + end.part_names + "), here " +
                 Hex16(end.local_part) + ", other PC " + Hex16(end.remote_part) + " (whole frame: here " +
                 Hex16(end.local_value) + ", other PC " + Hex16(end.remote_value) + ")");
    }
    for (const auto& n : notes_) {
        rep.note(n);
    }
    for (const auto& [k, v] : totals_) {
        rep.note(k + ": " + v);
    }
    // the newest checksums, with the inputs of the same frame (raw = player 1 buttons | player 2 buttons << 16)
    const size_t from = checks_.size() > kReportCommits ? checks_.size() - kReportCommits : 0;
    for (size_t k = from; k < checks_.size(); ++k) {
        const Check& c = checks_[k];
        uint64_t raw = 0;
        for (auto it = inputs_.rbegin(); it != inputs_.rend(); ++it) {
            if (it->first == c.frame) {
                raw = uint64_t(it->second[0].buttons) | (uint64_t(it->second[1].buttons) << 16);
                break;
            }
            if (it->first < c.frame) {
                break;
            }
        }
        rep.commit(static_cast<uint32_t>(c.frame), c.value, raw);
    }
    // the rewinds (the report keeps the newest kMaxResims; say how many there were when it could not hold them all)
    if (resim_total_ > resims_.size()) {
        rep.note("resims in all: " + std::to_string(resim_total_) + " (the newest " + std::to_string(resims_.size()) +
                 " listed)");
    }
    for (const auto& [from, depth] : resims_) {
        rep.resim(static_cast<uint32_t>(from), depth);
    }
    MR::Stamp st{year, month, day, hour, min, sec};
    return rep.render(st);
}

bool Recorder::Write(const std::string& dir, const EndFacts& end, std::string* err) {
    if (written_) {
        return true;
    }
    written_ = true;
    std::error_code ec;
    const fs::path d = U8Path(dir);
    fs::create_directories(d, ec);
    if (!fs::is_directory(d, ec)) {
        if (err) {
            *err = "cannot create the session folder";
        }
        return false;
    }
    bool ok = true;
    const auto text = [&](const char* name, const std::string& body) {
        if (WriteBytes(d / name, body.data(), body.size())) {
            files_.push_back(name);
        } else {
            ok = false;
        }
    };
    text("netplay.json", NetplayJson(end));
    text("handshake.log", HandshakeLog());
    if (!checks_.empty()) {
        text("checksums.csv", ChecksumsCsv());
    }
    if (end.kind == "desync" && !items_.empty()) {
        text("fight_items.csv", FightItemsCsv(end.item_names));
    }
    if (!inputs_.empty()) {
        const auto bin = InputsBin();
        if (WriteBytes(d / "inputs.bin", bin.data(), bin.size())) {
            files_.push_back("inputs.bin");
        } else {
            ok = false;
        }
    }
    const Netplay::MatchReport::Stamp now = Netplay::MatchReport::now_local();
    const std::string rep = ReportText(end, now.year, now.month, now.day, now.hour, now.min, now.sec);
    for (int n = 1; n <= 9; ++n) {
        const std::string name = Netplay::MatchReport::file_name(now, n);
        if (fs::exists(d / name, ec)) {
            continue;
        }
        if (WriteBytes(d / name, rep.data(), rep.size())) {
            files_.push_back(name);
        } else {
            ok = false;
        }
        break;
    }
    if (!ok && err) {
        *err = "some session files could not be written";
    }
    return ok;
}

std::string SessionDir(const char* env_session_dir, const std::string& user_dir, const std::string& stamp,
                       const std::string& side) {
    if (env_session_dir != nullptr && *env_session_dir != '\0') {
        return env_session_dir;
    }
    std::string base = user_dir.empty() ? std::string("user") : user_dir;
    if (base.back() != '/' && base.back() != '\\') {
        base += '/';
    }
    return base + "jstars/sessions/" + stamp + (side.empty() ? std::string() : "-" + side);
}

} // namespace JStars::Net::MatchFiles
