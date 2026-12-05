// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "netplay_profile.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string_view>

#include "fightstate_v102.h"
#include "native_online.h"

namespace JStars::Net::Profile {

namespace {

bool Set(const char* v) {
    return v != nullptr && *v != '\0';
}

std::string Hex32(uint64_t h) {
    char b[16];
    std::snprintf(b, sizeof b, "%08x", static_cast<unsigned>((h ^ (h >> 32)) & 0xFFFFFFFFu));
    return b;
}

// The value with spaces and '=' replaced (one config word), cut to 40 characters.
std::string Word(const char* v) {
    std::string s = v != nullptr ? v : "";
    if (s.size() > 40) {
        s.resize(40);
    }
    for (char& c : s) {
        if (c == ' ' || c == '=' || static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) >= 0x7F) {
            c = '_';
        }
    }
    return s.empty() ? "-" : s;
}

long ToLong(const char* v, long fallback) {
    if (!Set(v)) {
        return fallback;
    }
    char* end = nullptr;
    const long x = std::strtol(v, &end, 10);
    return end == v ? fallback : x;
}

#ifdef _WIN32
void PutEnv(const std::string& k, const std::string& v) {
    _putenv_s(k.c_str(), v.c_str());
}
#else
void PutEnv(const std::string& k, const std::string& v) {
    setenv(k.c_str(), v.c_str(), 1);
}
#endif

} // namespace

Settings Tester() {
    return Settings{};
}

EnvList TesterEnv() {
    const Settings s = Tester();
    EnvList e;
    e.emplace_back(kProfileVar, kTesterName);
    e.emplace_back("JSTARS_NETPLAY_WINDOW", std::to_string(s.window));
    e.emplace_back("JSTARS_NETPLAY_DET_TIME", s.det_time ? "1" : "0");
    e.emplace_back("JSTARS_NETPLAY_LOAD_SYNC", std::to_string(s.load_sync));
    e.emplace_back("JSTARS_NETPLAY_EPOCH", std::to_string(s.epoch_s));
    e.emplace_back("JSTARS_NETPLAY_RESIM_SETTLE", s.settle ? "1" : "0");
    e.emplace_back("JSTARS_NETPLAY_RESIM_GPU", s.gpu_journal ? "1" : "0");
    e.emplace_back("JSTARS_NETPLAY_DET_VOICE", s.det_voice ? "1" : "0");
    e.emplace_back("JSTARS_NETPLAY_DET_AUDIO", s.det_audio ? "1" : "0");
    e.emplace_back("JSTARS_CPU_MATH_DET", s.cpu_math_det ? "1" : "0");
    e.emplace_back("JSTARS_NETPLAY_END_EXIT_S", std::to_string(s.end_exit_s));
    e.emplace_back("JSTARS_FIGHTSTATE", s.fightstate);
    e.emplace_back("JSTARS_NETPLAY_DESYNC_ITEMS", std::to_string(s.desync_items));
    e.emplace_back("JSTARS_REPLAY_RECORD", s.record_replay ? "1" : "0");
    return e;
}

SessionSettings TesterSession() {
    return SessionSettings{};
}

EnvList TesterSessionEnv(bool record_perf) {
    const SessionSettings s = TesterSession();
    EnvList e;
    if (record_perf && s.perf_threads_s > 0) {
        e.emplace_back("JSTARS_PERF_THREADS_S", std::to_string(s.perf_threads_s));
    }
    if (s.crash_report) {
        e.emplace_back("JSTARS_CRASH_REPORT", "1");
    }
    return e;
}

bool NetplayRole(const char* value) {
    if (!Set(value)) {
        return false;
    }
    const std::string_view v(value);
    return v == "host" || (v.size() > 5 && (v.substr(0, 5) == "host:" || v.substr(0, 5) == "join:"));
}

int PadUsers(const char* netplay, const char* pad_users, bool* with_pads) {
    int users = 1;
    if (Set(pad_users)) {
        char* end = nullptr;
        const long v = std::strtol(pad_users, &end, 10);
        if (end != pad_users) {
            users = static_cast<int>(v < 1 ? 1 : v > 4 ? 4 : v);
        }
    }
    const bool link = NetplayRole(netplay);
    const bool replay = Set(netplay) && std::string_view(netplay) == "replay";
    if (with_pads != nullptr) {
        *with_pads = link || replay;
    }
    return link && users < 2 ? 2 : users;
}

bool TesterActive(const GetEnvFn& get) {
    const char* p = get ? get(kProfileVar) : nullptr;
    return Set(p) && std::string_view(p) == kTesterName;
}

EnvList Defaults(const GetEnvFn& get) {
    EnvList out;
    if (!get || !NetplayRole(get("JSTARS_NETPLAY"))) {
        return out;
    }
    const auto want = [&](const std::string& k, const std::string& v) {
        if (!Set(get(k.c_str()))) {
            out.emplace_back(k, v);
        }
    };
    if (TesterActive(get)) {
        for (const auto& [k, v] : TesterEnv()) {
            if (k != kProfileVar) {
                want(k, v);
            }
        }
        // Not in TesterEnv(): the launcher does not set it, so its own environment's value passes through to here.
        want("JSTARS_NETPLAY_NO_PAUSE", Tester().no_pause ? "1" : "0");
        // Solo screen (each PC draws its own player): on for linked tester sessions; this PC's player from the role.
        want(NativeOnline::kEnvScreen, Tester().native_screen ? "1" : "0");
        const char* role = get("JSTARS_NETPLAY");
        want(NativeOnline::kEnvMe, std::string_view(role).substr(0, 4) == "host" ? "0" : "1");
    } else {
        want("JSTARS_FIGHTSTATE", kBuiltinFightState);
    }
    return out;
}

namespace {
// A linked role or the session replay player (which redraws a recorded online session).
bool SoloSession(const char* netplay) {
    return NetplayRole(netplay) || (Set(netplay) && std::string_view(netplay) == "replay");
}
} // namespace

bool SoloScreen(const GetEnvFn& get) {
    return get && SoloSession(get("JSTARS_NETPLAY")) && NativeOnline::SettingOn(get(NativeOnline::kEnvScreen));
}

bool SoloScreen() {
    return SoloScreen([](const char* n) -> const char* { return std::getenv(n); });
}

int SoloScreenPlayer(const GetEnvFn& get) {
    if (!get || !SoloSession(get("JSTARS_NETPLAY"))) {
        return -1;
    }
    const int by_role = std::string_view(get("JSTARS_NETPLAY")).substr(0, 4) == "join" ? 1 : 0;
    return NativeOnline::MeSetting(get(NativeOnline::kEnvMe), by_role);
}

int SoloScreenPlayer() {
    return SoloScreenPlayer([](const char* n) -> const char* { return std::getenv(n); });
}

EnvList ApplyDefaults() {
    const EnvList d = Defaults([](const char* n) -> const char* { return std::getenv(n); });
    for (const auto& [k, v] : d) {
        PutEnv(k, v);
    }
    return d;
}

uint64_t Fnv64(const std::string& text) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (const char c : text) {
        h = (h ^ static_cast<uint8_t>(c)) * 0x100000001b3ull;
    }
    return h;
}

bool LoadFightStateList(const std::string& value, std::string& text, std::string& label, std::string& err) {
    text.clear();
    label.clear();
    if (value.empty()) {
        err = "no fight-state list (JSTARS_FIGHTSTATE is empty)";
        return false;
    }
    bool builtin = false;
    if (value == "builtin" || value == kBuiltinFightState) {
        text = std::string(FightState::kBuiltinV102);
        builtin = true;
    } else if (value.rfind("builtin:", 0) == 0) {
        err = "unknown built-in fight-state list '" + value.substr(8) + "' (this build has " +
              std::string(FightState::kBuiltinName) + ")";
        return false;
    } else {
        const std::filesystem::path p(std::u8string(value.begin(), value.end()));
        std::ifstream in(p, std::ios::binary);
        if (!in) {
            err = "cannot read the fight-state list file";
            return false;
        }
        std::ostringstream ss;
        ss << in.rdbuf();
        text = ss.str();
    }
    std::string canon;
    canon.reserve(text.size());
    for (const char c : text) {
        if (c != '\r') {
            canon.push_back(c);
        }
    }
    if (!builtin) {
        // A file: hand out the CR-free text, so everything digested from it (the label here, the manifest's region
        // list hash, the parsed list) is the same for a CRLF copy and an LF copy. The builtin text is used as is.
        text = canon;
    }
    label = (builtin ? "builtin-" + std::string(FightState::kBuiltinName) + "-" : std::string("file-")) +
            Hex32(Fnv64(canon));
    return true;
}

std::string ConfigText(const GetEnvFn& get, const std::string& mode, const std::string& build_label,
                       const std::string& fightstate_label) {
    const auto g = [&](const char* k) -> const char* { return get ? get(k) : nullptr; };
    const auto on_unless_0 = [&](const char* k) { const char* v = g(k); return (Set(v) && v[0] == '0') ? "0" : "1"; };
    const int window = std::clamp(static_cast<int>(ToLong(g("JSTARS_NETPLAY_WINDOW"), 0)), 0, 24);
    std::string t;
    const auto add = [&](const char* k, const std::string& v) {
        if (!t.empty()) {
            t += ' ';
        }
        t += k;
        t += '=';
        t += v;
    };
    add("mode", Word(mode.c_str()));
    add("build", Word(build_label.c_str()));
    add("window", std::to_string(window));
    const char* dt = g("JSTARS_NETPLAY_DET_TIME");
    add("det_time", Set(dt) && dt[0] == '1' ? "1" : "0");
    add("det_us", std::to_string(std::clamp<long>(ToLong(g("JSTARS_NETPLAY_DET_TIME_US"), 33333), 1000, 1000000)));
    add("load_sync", std::to_string(std::clamp<long>(ToLong(g("JSTARS_NETPLAY_LOAD_SYNC"), 1), 0, 2)));
    add("epoch", Set(g("JSTARS_NETPLAY_EPOCH")) ? Word(g("JSTARS_NETPLAY_EPOCH")) : std::string("default"));
    add("wall", on_unless_0("JSTARS_NETPLAY_DET_WALL"));
    add("layout", on_unless_0("JSTARS_NETPLAY_FIXED_LAYOUT"));
    if (Set(g("JSTARS_NETPLAY_LAYOUT_FLOOR"))) {
        add("layout_floor", Word(g("JSTARS_NETPLAY_LAYOUT_FLOOR")));
    }
    add("movie", on_unless_0("JSTARS_NETPLAY_DET_MOVIE"));
    add("voice", on_unless_0("JSTARS_NETPLAY_DET_VOICE")); // voice-line agreement (Input8.aux) must match
    const char* da = g("JSTARS_NETPLAY_DET_AUDIO");
    add("audio", Set(da) && da[0] == '1' ? "1" : "0"); // frame-paced guest audio (audio_gate.h), off by default
    const char* cri = g("JSTARS_NETPLAY_DET_CRI");
    add("cri", Set(cri) && cri[0] == '1' ? "1" : "0"); // CRI server on the frame clock (cri_clock_hook.cpp)
    add("free_ms", std::to_string(std::clamp<long>(ToLong(g("JSTARS_NETPLAY_DET_AUDIO_FREE_MS"), 2000), 0, 60000)));
    add("max_delay", Set(g("JSTARS_NETPLAY_MAX_DELAY")) ? Word(g("JSTARS_NETPLAY_MAX_DELAY")) : std::string("0"));
    if (window == 0) {
        add("state_sync", on_unless_0("JSTARS_NETPLAY_STATE_SYNC"));
        add("sync_every", Set(g("JSTARS_NETPLAY_SYNC_EVERY")) ? Word(g("JSTARS_NETPLAY_SYNC_EVERY")) : "60");
        if (Set(g("JSTARS_NETPLAY_SEED_LIST"))) {
            add("seed_list", "file");
        }
    } else {
        add("fightstate", Word(fightstate_label.c_str()));
        add("resim_gpu", on_unless_0("JSTARS_NETPLAY_RESIM_GPU"));
        add("resim_park", on_unless_0("JSTARS_NETPLAY_RESIM_PARK"));
        add("resim_settle", on_unless_0("JSTARS_NETPLAY_RESIM_SETTLE"));
        add("clock_stop", Set(g("JSTARS_NETPLAY_RESIM_CLOCK_STOP")) ? Word(g("JSTARS_NETPLAY_RESIM_CLOCK_STOP"))
                                                                     : std::string("60"));
    }
    if (const char* np = g("JSTARS_NETPLAY_NO_PAUSE"); Set(np) && np[0] != '0') {
        // No pause menu in online fights (no_pause.h): each PC masks only its own input, so two PCs that disagree
        // would still run alike, but one player could pause both games; refuse the link instead. Only when on, so
        // the texts (digests) of sessions without it stay as they were.
        add("no_pause", "1");
    }
    if (NativeOnline::SettingOn(g(NativeOnline::kEnvScreen))) {
        // Solo screen (solo_screen.h): the per-PC ranges it brings must match on both PCs. Only when on, so the texts
        // of sessions without it stay as they were. JSTARS_NETPLAY_NATIVE_ME is never part of the text (per PC).
        add("screen", "1");
    }
    if (const std::string w = NativeOnline::ConfigWord(g(NativeOnline::kEnvVar)); !w.empty()) {
        // Native Online Battle (native_online.h): both PCs must run the same fight mode and address table. Only the
        // table version; per-PC values (me, slots, local ranges) are never part of the text. Only when on, so every
        // other text stays as it was.
        add("native", w);
    }
    if (Set(g("JSTARS_NETPLAY_SAVE_ID"))) {
        // The session save both PCs boot from (online/session_save.h SaveId; the launcher sets it for every linked
        // start): two PCs on different saves never link. Only when set, so every other text stays as it was.
        add("save", Word(g("JSTARS_NETPLAY_SAVE_ID")));
    }
    if (Set(g("JSTARS_NETPLAY_AUTOSTART"))) {
        // The linked autostart's presses are part of the input stream: both PCs must run the same route (a PC that
        // navigates by hand against one that autostarts would split the menus). Only when set (digests of every
        // other session stay as they were), one short word, last: the base text is already close to the Hello's
        // 255-byte field and the digest covers the whole text, so a cut tail still refuses the link.
        // auto=<target>[.timeline][.movie][.probe-<hash of JSTARS_MENU_PROBE>] (.movie: the opening movie is kept,
        // JSTARS_NETPLAY_AUTOSTART_MOVIE=1; skipped by default)
        std::string w = Word(g("JSTARS_NETPLAY_AUTOSTART"));
        const char* ap = g("JSTARS_NETPLAY_AUTOSTART_PROBE");
        if (Set(ap) && ap[0] == '0') {
            w += ".timeline";
        }
        const char* am = g("JSTARS_NETPLAY_AUTOSTART_MOVIE");
        if (Set(am) && am[0] == '1') {
            w += ".movie";
        }
        if (Set(g("JSTARS_MENU_PROBE"))) {
            w += ".probe-" + Hex32(Fnv64(g("JSTARS_MENU_PROBE")));
        }
        add("auto", w);
    }
    return t;
}

std::string BuildLabel(const std::string& build_json, const std::string& scm_rev) {
    // A tiny reader for "build_id": "<value>" (the release's BUILD.json; written by the packager).
    const size_t k = build_json.find("\"build_id\"");
    if (k != std::string::npos) {
        size_t i = build_json.find(':', k);
        if (i != std::string::npos) {
            i = build_json.find('"', i);
            const size_t j = i == std::string::npos ? i : build_json.find('"', i + 1);
            if (i != std::string::npos && j != std::string::npos && j > i + 1 && j - i - 1 <= 31) {
                std::string v = build_json.substr(i + 1, j - i - 1);
                bool ok = true;
                for (const char c : v) {
                    ok = ok && c > 0x20 && c < 0x7F && c != '\\';
                }
                if (ok) {
                    return v;
                }
            }
        }
    }
    return "dev-" + scm_rev.substr(0, std::min<size_t>(7, scm_rev.size()));
}

std::string BuildLabelInDir(const std::string& exe_dir, const std::string& scm_rev) {
    std::string text;
    if (!exe_dir.empty()) {
        const std::filesystem::path p =
            std::filesystem::path(std::u8string(exe_dir.begin(), exe_dir.end())) / "BUILD.json";
        if (std::ifstream in(p, std::ios::binary); in) {
            std::ostringstream ss;
            ss << in.rdbuf();
            text = ss.str();
        }
    }
    return BuildLabel(text, scm_rev);
}

} // namespace JStars::Net::Profile
