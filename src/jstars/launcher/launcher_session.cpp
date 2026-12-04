// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <vector>

#include <nlohmann/json.hpp>

#include "jstars/launcher/launcher_session.h"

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

int Prune(const fs::path& root, int keep) {
    std::vector<fs::path> dirs;
    std::error_code ec;
    for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e2;
        if (it->is_directory(e2)) {
            dirs.push_back(it->path());
        }
    }
    std::sort(dirs.begin(), dirs.end(), [](const fs::path& a, const fs::path& b) {
        return a.filename().u8string() > b.filename().u8string();
    });
    int removed = 0;
    for (size_t i = static_cast<size_t>(std::max(1, keep)); i < dirs.size(); ++i) {
        std::error_code e2;
        fs::remove_all(dirs[i], e2);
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

} // namespace JStars::Launcher::Session
