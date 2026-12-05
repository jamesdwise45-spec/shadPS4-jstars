// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <vector>

#include <nlohmann/json.hpp>

#include "jstars/launcher/launcher_session.h"
#include "jstars/memory_reserve.h"

namespace JStars::Launcher::Session {

namespace fs = std::filesystem;

namespace {

std::tm Local(Clock::time_point t) {
    const std::time_t tt = Clock::to_time_t(t);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &tt);
#else
    localtime_r(&tt, &tm);
#endif
    return tm;
}

std::string Format(Clock::time_point t, const char* fmt) {
    const std::tm tm = Local(t);
    char buf[64];
    const size_t n = std::strftime(buf, sizeof(buf), fmt, &tm);
    return std::string(buf, n);
}

std::string Lower(std::string s) {
    for (auto& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

} // namespace

std::string Stamp(Clock::time_point t) {
    return Format(t, "%Y%m%d-%H%M%S");
}

std::string WhenText(Clock::time_point t) {
    return Format(t, "%Y-%m-%d %H:%M:%S");
}

std::string ExitHex(const std::optional<int>& code) {
    if (!code) {
        return {};
    }
    char buf[16];
    std::snprintf(buf, sizeof(buf), "0x%08X", static_cast<unsigned>(*code));
    return buf;
}

std::string InfoJson(const Info& i) {
    using json = nlohmann::ordered_json;
    json j;
    j["schema"] = 1;
    j["id"] = i.id;
    j["started"] = WhenText(i.started);
    j["ended"] = WhenText(i.ended);
    j["duration_s"] = static_cast<long long>(
        std::chrono::duration_cast<std::chrono::seconds>(i.ended - i.started).count());
    j["exit_code"] = i.exit_code ? json(*i.exit_code) : json(nullptr);
    j["exit_hex"] = i.exit_code ? json(ExitHex(i.exit_code)) : json(nullptr);
    j["crashed"] = i.Crashed();
    j["online"] = i.online;
    j["record_perf"] = i.record_perf;
    j["mode"] = i.mode;
    j["netplay"] = i.netplay;
    j["launcher"] = "native";
    return j.dump(4) + "\n";
}

int CollectLogs(const fs::path& log_dir, const fs::path& session_dir, fs::file_time_type since) {
    int copied = 0;
    std::error_code ec;
    const auto cutoff = since - std::chrono::seconds(5);
    for (fs::directory_iterator it(log_dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e2;
        if (!it->is_regular_file(e2) || it->last_write_time(e2) < cutoff || e2) {
            continue;
        }
        const auto u = it->path().filename().u8string();
        const std::string name = Lower(std::string(reinterpret_cast<const char*>(u.data()), u.size()));
        const fs::path dest = (name == "shad_log.txt" || name == "cusa01593.log")
                                  ? session_dir / "shad_log.txt"
                                  : session_dir / it->path().filename();
        fs::copy_file(it->path(), dest, fs::copy_options::overwrite_existing, e2);
        if (!e2) {
            ++copied;
        }
    }
    return copied;
}

namespace {
// The session recorder's folder (replay_file.h): <16 hex session id>-<host|join|local>.
bool IsRecorderFolder(const std::string& n) {
    const size_t dash = n.find('-');
    if (dash != 16) {
        return false;
    }
    for (size_t i = 0; i < 16; ++i) {
        if (!std::isxdigit(static_cast<unsigned char>(n[i]))) {
            return false;
        }
    }
    const std::string side = n.substr(17);
    return side == "host" || side == "join" || side == "local";
}
} // namespace

int Prune(const fs::path& root, int keep) {
    // Game-start folders (named by time) sort by name; recorder folders (named by session id) by when they were last
    // written. Each kind keeps its newest `keep`, so a game start and its recording stay or go together.
    std::vector<fs::path> starts;
    std::vector<std::pair<fs::file_time_type, fs::path>> recs;
    std::error_code ec;
    for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e2;
        if (!it->is_directory(e2)) {
            continue;
        }
        const auto u8 = it->path().filename().u8string();
        const std::string name(u8.begin(), u8.end());
        if (IsRecorderFolder(name)) {
            std::error_code e3;
            recs.emplace_back(fs::last_write_time(it->path(), e3), it->path());
        } else {
            starts.push_back(it->path());
        }
    }
    std::sort(starts.begin(), starts.end(), [](const fs::path& a, const fs::path& b) {
        return a.filename().u8string() > b.filename().u8string();
    });
    std::sort(recs.begin(), recs.end(), [](const auto& a, const auto& b) {
        return a.first != b.first ? a.first > b.first : a.second.filename().u8string() > b.second.filename().u8string();
    });
    const size_t k = static_cast<size_t>(std::max(1, keep));
    int removed = 0;
    for (size_t i = k; i < starts.size(); ++i) {
        std::error_code e2;
        fs::remove_all(starts[i], e2);
        removed += e2 ? 0 : 1;
    }
    for (size_t i = k; i < recs.size(); ++i) {
        std::error_code e2;
        fs::remove_all(recs[i].second, e2);
        removed += e2 ? 0 : 1;
    }
    return removed;
}

std::string BundlePathFromOutput(std::string_view text) {
    // "Support bundle ready (123 KB):" then "  <path>.zip"; the last .zip line wins.
    std::string found;
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t nl = text.find('\n', pos);
        if (nl == std::string_view::npos) {
            nl = text.size();
        }
        std::string_view line = text.substr(pos, nl - pos);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
            line.remove_suffix(1);
        }
        while (!line.empty() && line.front() == ' ') {
            line.remove_prefix(1);
        }
        if (line.size() > 4 && Lower(std::string(line.substr(line.size() - 4))) == ".zip" &&
            line.find(": ") == std::string_view::npos) {
            found = std::string(line);
        }
        pos = nl + 1;
    }
    return found;
}

bool VulkanStartFailure(std::string_view text) {
    // The renderer's fatal messages (vk_platform.cpp, vk_instance.cpp, vk_swapchain.cpp); an
    // assertion logs "Assertion Failed!" and the message on the next line.
    static constexpr std::string_view kSigns[] = {
        "Failed to create instance",
        "Failed to query Vulkan API version",
        "is required, but only",
        "Failed to enumerate physical devices",
        "No physical devices found",
        "Required Vulkan extension unavailable",
        "Required Vulkan feature unavailable",
        "Failed to create device",
        "Unable to find graphics and/or present queues",
        "Physical device reported no queues",
        "Failed to initialize Win32 surface",
        "Failed to create swapchain",
        "Failed to initialize VMA",
        "ErrorIncompatibleDriver",
        "ErrorInitializationFailed",
        "ErrorDeviceLost",
        "[Render.Vulkan] <Critical>",
    };
    for (const auto sign : kSigns) {
        if (text.find(sign) != std::string_view::npos) {
            return true;
        }
    }
    return false;
}

std::string CrashCause(const Info& info, std::string_view log_text, bool vulkan_check_ok) {
    if (info.exit_code == JStars::MemoryReserve::kExitNoMemory) {
        return JStars::MemoryReserve::kMessage; // the game's memory was refused (memory_reserve.h)
    }
    if (!info.Crashed() || info.ended < info.started || info.ended - info.started > kEarlyCrash) {
        return {};
    }
    if (!VulkanStartFailure(log_text) && vulkan_check_ok) {
        return {};
    }
    return "Your graphics driver may be too old or doesn't support Vulkan. Update it and try again.";
}

// ---- online 1v1 -----------------------------------------------------------------------------------

NetplayProfile TestNetplayDefaults() {
    NetplayProfile p;
    p.window = 8;
    p.det_time = true;
    p.load_sync = 1;
    p.epoch_s = 1764800000;
    return p;
}

int WindowOverride(const char* env, int profile_window) {
    if (env == nullptr || *env == '\0') {
        return profile_window;
    }
    char* end = nullptr;
    const long v = std::strtol(env, &end, 10);
    if (end == env) {
        return profile_window;
    }
    return static_cast<int>(std::clamp<long>(v, 0, 24));
}

std::vector<std::pair<std::string, std::string>> NetplayEnv(const NetplayProfile& p) {
    std::vector<std::pair<std::string, std::string>> env;
    const bool on = p.role != NetplayProfile::Role::Off;
    auto put = [&](const char* k, std::string v) { env.emplace_back(k, on ? std::move(v) : std::string()); };
    std::string role;
    if (p.role == NetplayProfile::Role::Host) {
        role = "host:" + std::to_string(p.port != 0 ? p.port : kNetplayPort);
    } else if (p.role == NetplayProfile::Role::Join) {
        role = "join:" + p.code;
    }
    put("JSTARS_NETPLAY", role);
    put("JSTARS_NETPLAY_ONLINE", "1"); // listen on the network, not only on this PC
    put("JSTARS_NETPLAY_HOST_IP", p.role == NetplayProfile::Role::Host ? p.host_ip : std::string());
    put("JSTARS_NETPLAY_CODE_FILE", p.role == NetplayProfile::Role::Host ? p.code_file : std::string());
    put("JSTARS_NETPLAY_STATUS_FILE", p.status_file);
    put("JSTARS_SIGNAL_URL", p.signal_url);
    put("JSTARS_NETPLAY_WINDOW", std::to_string(std::clamp(p.window, 0, 24)));
    put("JSTARS_NETPLAY_DET_TIME", p.det_time ? "1" : "0");
    put("JSTARS_NETPLAY_LOAD_SYNC", std::to_string(std::clamp(p.load_sync, 0, 2)));
    put("JSTARS_NETPLAY_EPOCH", std::to_string(p.epoch_s));
    put("JSTARS_FIGHTSTATE", p.fightstate);
    // developer switches that must never reach a tester's match; the TEST ONLY lobby autopilot (lobby_autopilot.h,
    // JSTARS_LOBBY_AUTOPILOT set) keeps the test impairment so automated pairs can run with lag and loss
    const char* ap = std::getenv("JSTARS_LOBBY_AUTOPILOT");
    const bool autopilot = ap != nullptr && *ap != '\0';
    if (!autopilot) {
        for (const char* k : {"JSTARS_NETPLAY_TEST_LAG_MS", "JSTARS_NETPLAY_TEST_LOSS_PCT",
                              "JSTARS_NETPLAY_TEST_SEED", "JSTARS_NETPLAY_TEST_LAG_WHEN"}) {
            env.emplace_back(k, std::string());
        }
    }
    // lobby sessions only (the lobby sets them itself)
    for (const char* k : {"JSTARS_NETPLAY_NONCE", "JSTARS_NETPLAY_SID", "JSTARS_NETPLAY_TOKEN", "JSTARS_NETPLAY_KEY"}) {
        env.emplace_back(k, std::string());
    }
    return env;
}

namespace {

bool ParseIpv4(std::string_view ip, unsigned (&b)[4]) {
    int part = 0;
    size_t i = 0;
    while (part < 4) {
        size_t digits = 0;
        unsigned v = 0;
        while (i < ip.size() && ip[i] >= '0' && ip[i] <= '9' && digits < 4) {
            v = v * 10 + unsigned(ip[i] - '0');
            ++i;
            ++digits;
        }
        if (digits == 0 || digits > 3 || v > 255) {
            return false;
        }
        b[part++] = v;
        if (part < 4) {
            if (i >= ip.size() || ip[i] != '.') {
                return false;
            }
            ++i;
        }
    }
    return i == ip.size();
}

bool Has(std::string_view hay, std::string_view needle) {
    return Lower(std::string(hay)).find(needle) != std::string::npos;
}

} // namespace

bool IsIpv4(std::string_view ip) {
    unsigned b[4];
    return ParseIpv4(ip, b);
}

AddressKind ClassifyAddress(const AdapterAddress& a) {
    unsigned b[4] = {0, 0, 0, 0};
    ParseIpv4(a.ip, b);
    if (b[0] == 127) {
        return AddressKind::ThisPc;
    }
    if (Has(a.adapter, "tailscale") || (b[0] == 100 && (b[1] & 0xC0) == 64)) {
        return AddressKind::Tailscale;
    }
    if (Has(a.adapter, "zerotier")) {
        return AddressKind::ZeroTier;
    }
    if (Has(a.adapter, "radmin") || b[0] == 26) {
        return AddressKind::Radmin;
    }
    if (b[0] == 10 || (b[0] == 172 && (b[1] & 0xF0) == 16) || (b[0] == 192 && b[1] == 168)) {
        return AddressKind::Lan;
    }
    return AddressKind::Internet;
}

const char* AddressKindName(AddressKind k) {
    switch (k) {
    case AddressKind::Tailscale: return "Tailscale";
    case AddressKind::ZeroTier: return "ZeroTier";
    case AddressKind::Radmin: return "Radmin VPN";
    case AddressKind::Lan: return "Home network";
    case AddressKind::Internet: return "Internet";
    case AddressKind::ThisPc: return "This PC only";
    case AddressKind::Typed: return "Typed";
    }
    return "?";
}

std::vector<AddressChoice> RankAddresses(const std::vector<AdapterAddress>& in) {
    std::vector<AddressChoice> out;
    for (const auto& a : in) {
        unsigned b[4];
        if (!ParseIpv4(a.ip, b) || (b[0] == 169 && b[1] == 254) || b[0] == 0 || b[0] >= 224) {
            continue;
        }
        const AddressKind k = ClassifyAddress(a);
        if (k == AddressKind::ThisPc) {
            continue; // added once, last
        }
        if (std::any_of(out.begin(), out.end(), [&](const AddressChoice& c) { return c.ip == a.ip; })) {
            continue;
        }
        out.push_back(AddressChoice{k, a.ip, std::string(AddressKindName(k)) + " " + a.ip});
    }
    std::stable_sort(out.begin(), out.end(), [](const AddressChoice& x, const AddressChoice& y) {
        return static_cast<int>(x.kind) < static_cast<int>(y.kind);
    });
    out.push_back(AddressChoice{AddressKind::ThisPc, "127.0.0.1",
                                std::string(AddressKindName(AddressKind::ThisPc)) + " (testing)"});
    return out;
}

namespace {

std::string_view Trim(std::string_view s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) {
        s.remove_suffix(1);
    }
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\xEF' ||
                          s.front() == '\xBB' || s.front() == '\xBF')) {
        s.remove_prefix(1);
    }
    return s;
}

bool Starts(std::string_view s, std::string_view p) {
    return s.substr(0, p.size()) == p;
}

} // namespace

NetplayLog ScanNetplayLog(std::string_view text) {
    NetplayLog r;
    static constexpr std::string_view kNet = "jstars netplay: ", kResim = "jstars resim: ";
    size_t pos = 0;
    while (pos < text.size()) {
        size_t nl = text.find('\n', pos);
        if (nl == std::string_view::npos) {
            nl = text.size();
        }
        const std::string_view line = Trim(text.substr(pos, nl - pos));
        pos = nl + 1;
        const bool error = line.find("<Error>") != std::string_view::npos ||
                           line.find("<Critical>") != std::string_view::npos;
        size_t at = line.find(kNet);
        std::string_view msg;
        if (at != std::string_view::npos) {
            msg = line.substr(at + kNet.size());
        } else if (error && (at = line.find(kResim)) != std::string_view::npos) {
            msg = line.substr(at + kResim.size());
        } else {
            continue;
        }
        if (error) {
            if (r.error.empty()) {
                r.error = std::string(msg);
            }
            continue;
        }
        if (Starts(msg, "hosting")) {
            r.hosting = true;
        } else if (msg == "waiting for the other player") {
            r.waiting = true;
        } else if (Starts(msg, "waiting for the other player's input") ||
                   Starts(msg, "first frame-derived time read answered") ||
                   Starts(msg, "load sync: first held frame") || Starts(msg, "load sync: frames ")) {
            r.linked = true;
        } else if (Starts(msg, "match ended at frame ")) {
            const size_t colon = msg.find(": ");
            r.ended = colon == std::string_view::npos ? std::string() : std::string(msg.substr(colon + 2));
        }
    }
    return r;
}

namespace {
// The game's error lines that are already one plain sentence for the player (game_link.cpp SetStatus texts, the
// connection ladder's reasons, join-code checks). Anything else on a "jstars netplay:/resim:" error line is developer
// detail: the dialog shows kUnexpectedEnd and the raw line stays in the log and the support bundle.
constexpr std::string_view kPlayerErrorStarts[] = {
    "Could not reach the other player",
    "The online lobby is closed",
    "The online service ",
    "The lobby",
    "That code ",
    "That join code ",
    "Type or paste the host's join code",
    "The join code holds no address",
    "This PC has no network address",
    "The connection could not be made",
    "The game was closed",
    "Hosting needs this PC's network address",
};

bool DeveloperWords(std::string_view t) {
    for (const std::string_view w : {"JSTARS_", "esim", "ollback", "frame ", "lockstep", "region", "snapshot",
                                     "checksum", "internal error", "{", "0x"}) {
        if (Has(t, w)) {
            return true;
        }
    }
    return false;
}
} // namespace

std::string NetplayEndText(const NetplayLog& log, std::string_view mode_name) {
    if (!log.error.empty()) {
        if (Has(log.error, "fightstate") || Has(log.error, "fight-state")) {
            return "A file online play needs is missing from this folder. Unzip the whole download again.";
        }
        if (Has(log.error, "network port")) {
            return "The game could not open its network port. Close other copies of the game, then try "
                   "again.";
        }
        for (const std::string_view p : kPlayerErrorStarts) {
            if (Starts(log.error, p) && !DeveloperWords(log.error)) {
                return log.error;
            }
        }
        return std::string(kUnexpectedEnd);
    }
    if (log.ended.empty()) {
        return {};
    }
    if (Has(log.ended, "went out of sync")) {
        // host_loop.cpp DesyncText names the frame: the log keeps it, the player doesn't need it
        return "The two games went out of sync, so the match was stopped on both PCs. Please send a support bundle.";
    }
    if (DeveloperWords(log.ended)) {
        return std::string(kUnexpectedEnd); // e.g. "Netplay stopped because of an internal error..."
    }
    std::string t = log.ended;
    if (Has(t, "match settings differ")) {
        t += " Most often one player has Enhanced mode on and the other has it off (you are in " +
             std::string(mode_name) + " mode).";
    }
    return t;
}

std::string CodeFromFile(std::string_view text) {
    const size_t nl = text.find('\n');
    return std::string(Trim(text.substr(0, nl)));
}

} // namespace JStars::Launcher::Session
