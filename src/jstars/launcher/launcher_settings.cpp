// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <nlohmann/json.hpp>

#include "jstars/launcher/launcher_settings.h"
#include "jstars/online/lobby_wire.h"

namespace JStars::Launcher {

namespace {

using json = nlohmann::json;

json ParseObject(std::string_view text, bool* bad) {
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB && static_cast<unsigned char>(text[2]) == 0xBF) {
        text.remove_prefix(3);
    }
    if (bad != nullptr) {
        *bad = false;
    }
    bool empty = true;
    for (const char c : text) {
        empty = empty && (c == ' ' || c == '\t' || c == '\r' || c == '\n');
    }
    if (empty) {
        return json::object();
    }
    json j = json::parse(text.begin(), text.end(), nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        if (bad != nullptr) {
            *bad = true;
        }
        return json::object();
    }
    return j;
}

// PowerShell writes booleans as true/false; older hand edits may hold 0/1 or "true".
bool Bool(const json& j, const char* k, bool d, std::string& note) {
    const auto it = j.find(k);
    if (it == j.end() || it->is_null()) {
        return d;
    }
    if (it->is_boolean()) {
        return it->get<bool>();
    }
    if (it->is_number_integer()) {
        return it->get<long long>() != 0;
    }
    if (it->is_string()) {
        const auto s = it->get<std::string>();
        if (s == "true" || s == "True" || s == "1") {
            return true;
        }
        if (s == "false" || s == "False" || s == "0") {
            return false;
        }
    }
    note += std::string(note.empty() ? "" : "; ") + k + " is not true or false";
    return d;
}

std::string Str(const json& j, const char* k) {
    const auto it = j.find(k);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

} // namespace

Settings ParseSettings(std::string_view text, std::string* note_out) {
    std::string note;
    bool bad = false;
    const json j = ParseObject(text, &bad);
    if (bad) {
        note = "launcher.json could not be read; starting fresh";
    }
    Settings s;
    s.game_dir = Str(j, "game_dir");
    if (const auto g = j.find("game"); g != j.end() && g->is_object()) {
        GameStamp st;
        st.title_id = Str(*g, "title_id");
        st.app_ver = Str(*g, "app_ver");
        st.eboot_sha256 = Str(*g, "eboot_sha256");
        st.eboot_known = Bool(*g, "eboot_known", false, note);
        st.npbind = Bool(*g, "npbind", false, note);
        s.game = st;
    }
    s.online = Bool(j, "online", false, note);
    s.record_perf = Bool(j, "record_perf", true, note);
    s.art_built = Bool(j, "art_built", false, note);
    if (const auto k = j.find("keep_sessions"); k != j.end() && k->is_number_integer()) {
        const auto n = k->get<long long>();
        s.keep_sessions = n < 1 ? 1 : n > 1000 ? 1000 : static_cast<int>(n);
        if (n == 10) {
            s.keep_sessions = Settings{}.keep_sessions; // 10 was the old default (no row sets it): now 30
        }
    }
    s.online_name = Str(j, "online_name");
    s.signal_url = Str(j, "signal_url");
    if (!JStars::Online::Lobby::signal_url_ok(s.signal_url)) {
        s.signal_url.clear();
    }
    s.install_id = Str(j, "install_id");
    if (s.install_id.size() != 32 ||
        s.install_id.find_first_not_of("0123456789abcdef") != std::string::npos) {
        s.install_id.clear();
    }
    std::string mode_note;
    if (const auto m = Mode::FromLauncherJson(text, &mode_note)) {
        s.mode = *m;
    } else if (!bad && !mode_note.empty()) {
        note += (note.empty() ? "" : "; ") + mode_note;
    }
    if (note_out != nullptr) {
        *note_out = note;
    }
    return s;
}

std::string ReleaseSignalUrl(std::string_view text) {
    const Settings s = ParseSettings(text); // same reader, same address check
    return s.signal_url;
}

std::string DumpSettings(const Settings& s, std::string_view previous) {
    json j = ParseObject(previous, nullptr);
    j["schema"] = 1;
    j["game_dir"] = s.game_dir;
    if (s.game) {
        j["game"] = json{{"title_id", s.game->title_id},
                         {"app_ver", s.game->app_ver},
                         {"eboot_sha256", s.game->eboot_sha256},
                         {"eboot_known", s.game->eboot_known},
                         {"npbind", s.game->npbind}};
    } else {
        j["game"] = nullptr;
    }
    j["online"] = s.online;
    j["record_perf"] = s.record_perf;
    j["keep_sessions"] = s.keep_sessions;
    j["art_built"] = s.art_built;
    j["online_name"] = s.online_name;
    j["signal_url"] = s.signal_url;
    if (!s.install_id.empty()) {
        j["install_id"] = s.install_id;
    }
    j["mode"] = Mode::Key(s.mode);
    return j.dump(4) + "\n";
}

} // namespace JStars::Launcher
