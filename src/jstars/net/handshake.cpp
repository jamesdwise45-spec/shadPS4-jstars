// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "handshake.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <utility>
#include <vector>

#include "jstars/netcore/hash.h"
#include "jstars/netcore/wire.h"
#include "jstars/online/mode_words.h"
#include "jstars/online/session_save.h"

#if defined(_M_X64) || defined(__x86_64__) || defined(_M_IX86) || defined(__i386__)
#define JSTARS_NET_X86 1
#include <xmmintrin.h>
#endif

namespace JStars::Net {

using Netcore::HashBytes;
using Netcore::HashCombine;
using Netcore::Mix64;

// ------------------------------------------------------------------------------------------------------------ texts

static std::string GameVersionName(uint32_t v) {
    return "v" + std::to_string(v / 100) + "." + (v % 100 < 10 ? "0" : "") + std::to_string(v % 100);
}

static std::string Label(const HandshakeInfo& i) {
    if (!i.build_label.empty())
        return i.build_label;
    char b[24];
    std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(i.build_id));
    return b;
}

// "k=v k=v" -> pairs in order (words without '=' are ignored).
static std::vector<std::pair<std::string, std::string>> ConfigWords(const std::string& text) {
    std::vector<std::pair<std::string, std::string>> out;
    size_t i = 0;
    while (i < text.size()) {
        while (i < text.size() && text[i] == ' ')
            ++i;
        size_t j = i;
        while (j < text.size() && text[j] != ' ')
            ++j;
        const std::string w = text.substr(i, j - i);
        const size_t eq = w.find('=');
        if (eq != std::string::npos && eq > 0)
            out.emplace_back(w.substr(0, eq), w.substr(eq + 1));
        i = j;
    }
    return out;
}

static std::string ConfigLabel(const std::string& key) {
    static const std::pair<const char*, const char*> kLabels[] = {
        {"window", "prediction window"},  {"det_time", "frame clock"},  {"det_us", "frame length"},
        {"load_sync", "load sync"},       {"epoch", "in-game date"},    {"wall", "wall clock"},
        {"layout", "memory layout"},      {"movie", "movie clock"},     {"max_delay", "input delay limit"},
        {"state_sync", "start-state sync"}, {"sync_every", "sync check"}, {"profile", "netplay profile"},
        {"voice", "voice-line agreement"}, {"audio", "frame-paced audio"}, {"cri", "CRI frame clock"},
        {"free_ms", "audio free-run limit"}, {"auto", "menu autostart"}, {"no_pause", "no pause in online fights"},
    };
    for (const auto& [k, v] : kLabels)
        if (key == k)
            return v;
    return key;
}

namespace {
struct ConfigDiff {
    std::string key, mine, theirs; // key "" = nothing to name
};
} // namespace

// The first setting that differs between two config texts (a cut text's keys past its end are not judged).
static ConfigDiff FirstConfigDifference(const std::string& local_text, const std::string& remote_text,
                                        bool local_partial, bool remote_partial) {
    if (local_text.empty() || remote_text.empty())
        return {};
    auto mine = ConfigWords(local_text), theirs = ConfigWords(remote_text);
    // a cut text: its last word may be cut too, and keys after it are unknown (not "not set")
    if (local_partial && !mine.empty())
        mine.pop_back();
    if (remote_partial && !theirs.empty())
        theirs.pop_back();
    const auto find = [](const std::vector<std::pair<std::string, std::string>>& v, const std::string& k) {
        for (const auto& kv : v)
            if (kv.first == k)
                return kv.second;
        return std::string("(not set)");
    };
    std::vector<std::string> keys;
    for (const auto& kv : mine)
        keys.push_back(kv.first);
    for (const auto& kv : theirs)
        if (std::find(keys.begin(), keys.end(), kv.first) == keys.end())
            keys.push_back(kv.first);
    const auto has = [](const std::vector<std::pair<std::string, std::string>>& v, const std::string& k) {
        return std::any_of(v.begin(), v.end(), [&](const auto& kv) { return kv.first == k; });
    };
    for (const std::string& k : keys) {
        if ((local_partial && !has(mine, k)) || (remote_partial && !has(theirs, k)))
            continue;
        const std::string a = find(mine, k), b = find(theirs, k);
        if (a == b)
            continue;
        return ConfigDiff{k, a, b};
    }
    return {};
}

// Player words: only the mode, the session save and the build are named; every internal switch reads as a different
// build (ZIP_REVIEW: a player can't act on "prediction window", and the shipped launcher sets them all alike).
std::string ConfigDifferenceText(const std::string& local_text, const std::string& remote_text, bool local_partial,
                                 bool remote_partial) {
    const ConfigDiff d = FirstConfigDifference(local_text, remote_text, local_partial, remote_partial);
    if (d.key.empty())
        return {};
    if (d.key == "save") // the session save ids (online/session_save.h SaveId): hashes mean nothing to a player
        return std::string("the session save differs. ") + Online::SessionSave::kSavesDifferText;
    if (d.key == "mode") // the lobby catches this first; this is the backstop, in the lobby's own words
        return Online::ModeMismatchText("The other player", d.theirs, d.mine);
    if (d.key == "build")
        return "the build differs (theirs " + d.theirs + ", yours " + d.mine + "). Both players need the same build.";
    return "a different build. Both players need the same build.";
}

// Log words (the session trace, support bundles): the key, its label and both values.
std::string ConfigDifferenceDetail(const std::string& local_text, const std::string& remote_text, bool local_partial,
                                   bool remote_partial) {
    const ConfigDiff d = FirstConfigDifference(local_text, remote_text, local_partial, remote_partial);
    if (d.key.empty())
        return {};
    const std::string label = ConfigLabel(d.key);
    return label + (label == d.key ? std::string() : " (" + d.key + ")") + " differs (theirs " + d.theirs +
           ", yours " + d.mine + ")";
}

std::string RefusalText(Refusal r, uint8_t their_net_version) {
    switch (r) {
    case Refusal::None: return {};
    case Refusal::NetVersion:
        return "The other player has a different netplay version (theirs " + std::to_string(their_net_version) +
               ", yours " + std::to_string(kNetVersion) + "). Both players need the same release.";
    case Refusal::Session:
        return "That join code is for an earlier session (the host may have restarted). Ask the host for the current code.";
    case Refusal::Timeout:
        return "Could not reach the other player. Check the join code. Over the internet the host must forward the UDP "
               "port in the code on their router, or both PCs must be on the same VPN (Tailscale, ZeroTier). On the "
               "host's PC, Windows Firewall must allow shadps4.exe.";
    default: break;
    }
    HandshakeInfo none;
    return RefusalText(r, none, none);
}

std::string RefusalText(Refusal r, const HandshakeInfo& local, const HandshakeInfo& remote) {
    switch (r) {
    case Refusal::None: return {};
    case Refusal::NetVersion:
    case Refusal::Session:
    case Refusal::Timeout: return RefusalText(r, uint8_t(0));
    case Refusal::CoreVersion:
        return "The other player has a different netplay version (theirs " + std::to_string(remote.core_protocol) +
               ", yours " + std::to_string(local.core_protocol) + "). Both players need the same release.";
    case Refusal::BothHost: return "Both players chose Host. One player hosts; the other joins with the host's code.";
    case Refusal::BothJoin: return "Both players chose Join. One player hosts; the other joins with the host's code.";
    case Refusal::Build:
        return "The other player is on build " + Label(remote) + "; you are on build " + Label(local) +
               ". Both players need the same release.";
    case Refusal::GameVersion:
        return "Game version differs (theirs " + GameVersionName(remote.game_version) + ", yours " +
               GameVersionName(local.game_version) + "). Both players need the same game version.";
    case Refusal::Eboot:
        return "Game version differs: the two game dumps are not identical. Both players need the same game files.";
    case Refusal::Config: {
        const std::string why = ConfigDifferenceText(local.config_text, remote.config_text, local.config_text_partial,
                                                     remote.config_text_partial);
        if (why.rfind("The other player is set to ", 0) == 0)
            return why; // a mode mismatch: one whole plain sentence (Online::ModeMismatchText)
        if (!why.empty())
            return "Match settings differ between the two PCs: " + why;
        return "Match settings differ between the two PCs. Both players need the same netplay settings.";
    }
    case Refusal::CpuMath: return "These two PCs can't play each other yet. Please send a support bundle from both PCs.";
    case Refusal::Delay:
        return "Input delay setting differs (theirs " + std::to_string(remote.input_delay) + ", yours " +
               std::to_string(local.input_delay) + "). Set the same input delay on both PCs.";
    }
    return "The other player's game could not be matched with yours.";
}

Verdict Compare(const HandshakeInfo& a, const HandshakeInfo& b) {
    Refusal r = Refusal::None;
    if (a.core_protocol != b.core_protocol)
        r = Refusal::CoreVersion;
    else if (a.role == b.role)
        r = a.role == Role::Host ? Refusal::BothHost : Refusal::BothJoin;
    else if (a.session_nonce != b.session_nonce)
        r = Refusal::Session;
    else if (a.build_id != b.build_id)
        r = Refusal::Build;
    else if (a.game_version != b.game_version)
        r = Refusal::GameVersion;
    else if (EbootKnown(a.eboot_sha256) && EbootKnown(b.eboot_sha256) && a.eboot_sha256 != b.eboot_sha256)
        r = Refusal::Eboot; // an unknown hash on either PC skips the check (both PCs decide the same way)
    else if (a.config_digest != b.config_digest)
        r = Refusal::Config;
    else if (a.determinism_digest != b.determinism_digest || a.mxcsr != b.mxcsr)
        r = Refusal::CpuMath;
    else if (a.input_delay != b.input_delay)
        r = Refusal::Delay;
    Verdict v;
    v.reason = r;
    v.message = RefusalText(r, a, b);
    return v;
}

// ------------------------------------------------------------------------------------------------- CPU math digest

void IntrinsicRecip(const float in[4], float rcp_out[4], float rsqrt_out[4]) {
#ifdef JSTARS_NET_X86
    const __m128 v = _mm_loadu_ps(in);
    _mm_storeu_ps(rcp_out, _mm_rcp_ps(v));
    _mm_storeu_ps(rsqrt_out, _mm_rsqrt_ps(v));
#else
    for (int i = 0; i < 4; ++i) {
        rcp_out[i] = 1.0f / in[i];
        rsqrt_out[i] = 1.0f / std::sqrt(in[i]);
    }
#endif
}

uint32_t ReadMxcsr() {
#ifdef JSTARS_NET_X86
    return _mm_getcsr() & ~0x3Fu;
#else
    return 0;
#endif
}

static float BitsToFloat(uint32_t u) {
    float f;
    std::memcpy(&f, &u, 4);
    return f;
}

// Input lane `lane` of vector `i`: a fixed, platform-independent bit pattern.
static uint32_t DigestInput(uint32_t i, uint32_t lane) {
    static constexpr uint32_t kSpecial[] = {
        0x00000000u, 0x80000000u, 0x7F800000u, 0xFF800000u, // +-0, +-inf
        0x00000001u, 0x007FFFFFu, 0x80400000u, 0x00800000u, // denormals, smallest normal
        0x3F800000u, 0x3F7FFFFFu, 0x3F800001u, 0x40000000u, // 1, its neighbours, 2
        0x7F7FFFFFu, 0x7E800000u, 0x01000000u, 0x7FC00000u, // largest, big, small, NaN
    };
    const uint32_t k = i * 4 + lane;
    if (k < sizeof(kSpecial) / sizeof(kSpecial[0]))
        return kSpecial[k];
    const uint64_t r = Mix64(0x4A535243'50444947ULL ^ uint64_t(k));
    switch (i & 3) {
    case 0: // every mantissa pattern near 1.0 (the table index bits matter most)
        return 0x3F800000u | uint32_t(r & 0x7FFFFF);
    case 1: // whole normal exponent range, both signs
        return uint32_t(r & 0x807FFFFF) | (uint32_t(1 + (r >> 32) % 254) << 23);
    case 2: // powers of two and their neighbours
        return (uint32_t(1 + (r >> 8) % 254) << 23) + uint32_t(int32_t(r % 5) - 2) * ((r >> 40) & 1);
    default: // raw bits (denormals, NaNs included)
        return uint32_t(r >> 16);
    }
}

uint64_t DeterminismDigest(RecipFn fn) {
    if (!fn)
        fn = IntrinsicRecip;
    uint64_t h = Mix64(0x4A53'4D41'5448ULL ^ uint64_t(ReadMxcsr() & 0xFFC0u));
    float in[4], rc[4], rs[4];
    uint32_t block[64];
    int nb = 0;
    for (uint32_t i = 0; i < uint32_t(kDigestVectors); ++i) {
        for (uint32_t l = 0; l < 4; ++l)
            in[l] = BitsToFloat(DigestInput(i, l));
        fn(in, rc, rs);
        for (int l = 0; l < 4; ++l) {
            uint32_t a, b;
            std::memcpy(&a, &rc[l], 4);
            std::memcpy(&b, &rs[l], 4);
            block[nb++] = a;
            block[nb++] = b;
        }
        if (nb == 64) {
            h = HashBytes(block, sizeof(block), h);
            nb = 0;
        }
    }
    if (nb)
        h = HashBytes(block, sizeof(uint32_t) * size_t(nb), h);
    return h;
}

uint64_t CpuMathHandshakeValue(RecipFn fn, bool patching_path, uint64_t sites_left_native) {
    uint64_t d = DeterminismDigest(fn);
    if (patching_path && sites_left_native != 0) {
        // A site left native computes this CPU's own bits: refuse rather than desync later.
        d ^= 0x9E3779B97F4A7C15ULL * sites_left_native;
    }
    return d;
}

// ---------------------------------------------------------------------------------------------------------- packets

bool IsNetPacket(const uint8_t* p, size_t n) { return n >= 2 && p[0] == 'J' && p[1] == 'H'; }

static void WriteHeader(Netcore::Writer& w, NetPacket type, uint64_t nonce) {
    w.U16(kNetMagic);
    w.U8(kNetVersion);
    w.U8(uint8_t(type));
    w.U64(nonce);
}

bool DecodeNetHeader(std::span<const uint8_t> data, NetHeader& out) {
    Netcore::Reader r(data.data(), data.size());
    if (r.U16() != kNetMagic)
        return false;
    out.version = r.U8();
    out.type = NetPacket(r.U8());
    out.nonce = r.U64();
    return r.Ok();
}

size_t EncodeHello(const HandshakeInfo& i, bool have_yours, uint8_t* buf, size_t cap) {
    Netcore::Writer w(buf, cap);
    WriteHeader(w, NetPacket::Hello, i.session_nonce);
    w.U8(uint8_t(i.role));
    w.U8(have_yours ? 1 : 0);
    w.U8(i.core_protocol);
    w.U8(i.input_delay);
    w.U64(i.build_id);
    const size_t ll = std::min(i.build_label.size(), kMaxBuildLabel);
    w.U8(uint8_t(ll));
    w.Bytes(i.build_label.data(), ll);
    w.U32(i.game_version);
    w.Bytes(i.eboot_sha256.data(), 32);
    w.U64(i.config_digest);
    w.U64(i.determinism_digest);
    w.U32(i.mxcsr);
    // Optional trailing fields (older Hellos end here): the readable config text. First field: up to kLegacyConfigText
    // bytes, cut after a whole word; extension: the rest (tag, u16 length), always present when the first field is full
    // so the reader can tell a complete text from a cut one.
    const std::string text = i.config_text.substr(0, std::min(i.config_text.size(), kMaxConfigText));
    if (!text.empty()) {
        size_t cl = text.size();
        if (cl > kLegacyConfigText) {
            cl = kLegacyConfigText;
            const size_t sp = text.rfind(' ', kLegacyConfigText);
            if (sp != std::string::npos && sp > 0)
                cl = sp; // the extension starts with the space
        }
        w.U8(uint8_t(cl));
        w.Bytes(text.data(), cl);
        if (cl < text.size() || cl == kLegacyConfigText) {
            const size_t rest = text.size() - cl;
            w.U8(kConfigExtTag);
            w.U16(uint16_t(rest));
            w.Bytes(text.data() + cl, rest);
        }
    }
    return w.Ok() ? w.Size() : 0;
}

bool DecodeHello(std::span<const uint8_t> data, HandshakeInfo& out, bool& have_yours) {
    NetHeader h;
    if (!DecodeNetHeader(data, h) || h.version != kNetVersion || h.type != NetPacket::Hello)
        return false;
    Netcore::Reader r(data.data(), data.size());
    r.U16();
    r.U8();
    r.U8();
    HandshakeInfo i;
    i.session_nonce = r.U64();
    const uint8_t role = r.U8();
    const uint8_t hy = r.U8();
    i.core_protocol = r.U8();
    i.input_delay = r.U8();
    i.build_id = r.U64();
    const uint8_t ll = r.U8();
    if (ll > kMaxBuildLabel)
        return false;
    char label[kMaxBuildLabel];
    if (!r.Bytes(label, ll))
        return false;
    i.build_label.clear();
    for (int k = 0; k < ll; ++k) // printable ASCII only: the label is shown in a sentence
        i.build_label.push_back((label[k] >= 0x20 && label[k] < 0x7F) ? label[k] : '?');
    i.game_version = r.U32();
    r.Bytes(i.eboot_sha256.data(), 32);
    i.config_digest = r.U64();
    i.determinism_digest = r.U64();
    i.mxcsr = r.U32();
    if (!r.Ok() || role > 1 || hy > 1)
        return false;
    if (r.Remaining() > 0) {
        const uint8_t cl = r.U8();
        char text[kMaxConfigText];
        if (!r.Bytes(text, cl))
            return false;
        size_t total = cl;
        bool ext = false;
        if (r.Remaining() >= 3 && data[data.size() - r.Remaining()] == kConfigExtTag) {
            r.U8();
            const uint16_t n = r.U16();
            if (size_t(n) > kMaxConfigText - cl || !r.Bytes(text + cl, n))
                return false;
            total += n;
            ext = true;
        }
        for (size_t k = 0; k < total; ++k) // printable ASCII only: shown in a sentence
            i.config_text.push_back((text[k] >= 0x20 && text[k] < 0x7F) ? text[k] : '?');
        i.config_text_partial = cl == kLegacyConfigText && !ext;
    }
    i.role = Role(role);
    have_yours = hy != 0;
    out = i;
    return true;
}

size_t EncodeWrongSession(uint64_t their_nonce, uint8_t* buf, size_t cap) {
    Netcore::Writer w(buf, cap);
    WriteHeader(w, NetPacket::WrongSession, their_nonce);
    return w.Ok() ? w.Size() : 0;
}

size_t EncodeEnd(uint64_t nonce, EndCode code, int32_t frame, uint8_t* buf, size_t cap) {
    Netcore::Writer w(buf, cap);
    WriteHeader(w, NetPacket::End, nonce);
    w.U8(uint8_t(code));
    w.U32(uint32_t(frame));
    return w.Ok() ? w.Size() : 0;
}

bool DecodeEnd(std::span<const uint8_t> data, EndCode& code, int32_t& frame) {
    NetHeader h;
    if (!DecodeNetHeader(data, h) || h.version != kNetVersion || h.type != NetPacket::End)
        return false;
    Netcore::Reader r(data.data(), data.size());
    r.U16();
    r.U8();
    r.U8();
    r.U64();
    const uint8_t c = r.U8();
    const int32_t f = int32_t(r.U32());
    if (!r.Ok() || c < 1 || c > 3)
        return false;
    code = EndCode(c);
    frame = f;
    return true;
}

// ---------------------------------------------------------------------------------------------------- state machine

Handshake::Handshake(const HandshakeInfo& local, int timeout_ms) : local_(local), timeout_ms_(timeout_ms) {
    if (local_.build_label.size() > kMaxBuildLabel)
        local_.build_label.resize(kMaxBuildLabel);
    if (local_.config_text.size() > kMaxConfigText)
        local_.config_text.resize(kMaxConfigText);
}

void Handshake::Start(int64_t now_us) {
    start_us_ = now_us;
    send_now_ = true;
}

void Handshake::Refuse(Refusal r, std::string msg) {
    if (state_ != State::Pending)
        return;
    state_ = State::Refused;
    verdict_.reason = r;
    verdict_.message = std::move(msg);
}

void Handshake::OnHello(const HandshakeInfo& remote, bool remote_has_mine, int64_t now_us) {
    (void)now_us;
    if (!have_remote_)
        send_now_ = true; // tell them at once that we have theirs
    have_remote_ = true;
    remote_ = remote;
    if (remote_has_mine)
        remote_has_mine_ = true;
    if (state_ != State::Pending)
        return;
    const Verdict v = Compare(local_, remote_);
    if (!v.Ok()) {
        Refuse(v.reason, v.message);
        return;
    }
    if (remote_has_mine_)
        state_ = State::Agreed;
}

void Handshake::OnVersionMismatch(uint8_t their_version) {
    Refuse(Refusal::NetVersion, RefusalText(Refusal::NetVersion, their_version));
}

void Handshake::OnWrongSession() { Refuse(Refusal::Session, RefusalText(Refusal::Session)); }

void Handshake::Poll(int64_t now_us) {
    if (start_us_ < 0)
        start_us_ = now_us;
    if (state_ == State::Pending && timeout_ms_ > 0 && now_us - start_us_ > int64_t(timeout_ms_) * 1000) {
        state_ = State::TimedOut;
        verdict_.reason = Refusal::Timeout;
        verdict_.message = RefusalText(Refusal::Timeout);
    }
}

bool Handshake::WantSend(int64_t now_us) {
    if (state_ == State::TimedOut)
        return false;
    if (send_now_ || now_us - last_send_us_ >= 100'000) {
        send_now_ = false;
        last_send_us_ = now_us;
        return true;
    }
    return false;
}

size_t Handshake::BuildHello(uint8_t* buf, size_t cap) const { return EncodeHello(local_, have_remote_, buf, cap); }

} // namespace JStars::Net
