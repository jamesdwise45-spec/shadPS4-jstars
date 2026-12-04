// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// status.h -- the connection status file the game writes while the ladder runs (user/jstars/net_status.txt next to the
// join code, or JSTARS_NETPLAY_STATUS_FILE) and the launcher reads for its "Connecting... / Connected" line. One
// "key=value" per line; unknown keys are skipped, so either side may add some. No addresses in it.
//   state=connecting|waiting|connected|failed   path=lan|vpn|ipv6|router|punch|peer|relay   rtt_ms=12
//   peer_seen=1   code_ready=1   detail=lan ok 3 ms; vpn none; ...   reason=<plain words when failed>
// Header-only (the launcher links no netplay code).
#pragma once

#include <cstdlib>
#include <string>
#include <string_view>

namespace JStars::Net::Traversal {

struct NetStatus {
    std::string state;    // "" = no file yet
    std::string path;
    int rtt_ms = -1;
    bool peer_seen = false;
    bool code_ready = false;
    std::string detail;
    std::string reason;
};

inline std::string FormatNetStatus(const NetStatus& s) {
    auto clean = [](std::string v) {
        for (char& c : v) {
            if (c == '\n' || c == '\r') {
                c = ' ';
            }
        }
        return v;
    };
    std::string out = "state=" + clean(s.state) + "\n";
    if (!s.path.empty()) {
        out += "path=" + clean(s.path) + "\n";
    }
    if (s.rtt_ms >= 0) {
        out += "rtt_ms=" + std::to_string(s.rtt_ms) + "\n";
    }
    out += std::string("peer_seen=") + (s.peer_seen ? "1" : "0") + "\n";
    out += std::string("code_ready=") + (s.code_ready ? "1" : "0") + "\n";
    if (!s.detail.empty()) {
        out += "detail=" + clean(s.detail) + "\n";
    }
    if (!s.reason.empty()) {
        out += "reason=" + clean(s.reason) + "\n";
    }
    return out;
}

inline NetStatus ParseNetStatus(std::string_view text) {
    NetStatus s;
    while (!text.empty()) {
        const size_t nl = text.find('\n');
        std::string_view line = text.substr(0, nl);
        text = nl == std::string_view::npos ? std::string_view() : text.substr(nl + 1);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        const size_t eq = line.find('=');
        if (eq == std::string_view::npos) {
            continue;
        }
        const std::string_view k = line.substr(0, eq);
        const std::string v(line.substr(eq + 1));
        if (k == "state") {
            s.state = v;
        } else if (k == "path") {
            s.path = v;
        } else if (k == "rtt_ms") {
            s.rtt_ms = std::atoi(v.c_str());
        } else if (k == "peer_seen") {
            s.peer_seen = v == "1";
        } else if (k == "code_ready") {
            s.code_ready = v == "1";
        } else if (k == "detail") {
            s.detail = v;
        } else if (k == "reason") {
            s.reason = v;
        }
    }
    return s;
}

// The launcher's words for a path ("Connected - same home network, 3 ms").
inline const char* PathWords(std::string_view path) {
    if (path == "lan") return "same home network";
    if (path == "vpn") return "VPN app";
    if (path == "ipv6") return "IPv6";
    if (path == "router") return "router port opened automatically";
    if (path == "public") return "direct internet";
    if (path == "punch") return "direct through both routers";
    if (path == "peer") return "direct";
    if (path == "relay") return "relay server";
    return "direct";
}

} // namespace JStars::Net::Traversal
