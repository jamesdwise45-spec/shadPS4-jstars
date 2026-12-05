// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "jstars/net/menu_probe.h"

#include <vector>

namespace JStars::Net::MenuProbe {

namespace {

constexpr const char* kNames[] = {"boot", "title", "press", "save", "menu", "fb", "charsel"};

std::string Trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) {
        ++a;
    }
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) {
        --b;
    }
    return s.substr(a, b - a);
}

std::vector<std::string> Split(const std::string& s, char sep) {
    std::vector<std::string> out;
    size_t from = 0;
    for (;;) {
        const size_t at = s.find(sep, from);
        out.push_back(s.substr(from, at == std::string::npos ? std::string::npos : at - from));
        if (at == std::string::npos) {
            return out;
        }
        from = at + 1;
    }
}

bool KnownType(const std::string& t) {
    return t == "u8" || t == "u16" || t == "u32" || t == "s32" || t == "f32" || t == "eoff";
}
bool KnownOp(const std::string& op) {
    return op == "==" || op == "!=" || op == "<" || op == ">" || op == "<=" || op == ">=";
}
bool Compare(double v, const std::string& op, double value) {
    if (op == "==") return v == value;
    if (op == "!=") return v != value;
    if (op == "<") return v < value;
    if (op == ">") return v > value;
    if (op == "<=") return v <= value;
    if (op == ">=") return v >= value;
    return false;
}

bool ParseNumber(const std::string& t, double* out) {
    if (t.empty()) {
        return false;
    }
    try {
        size_t used = 0;
        if (t.size() > 2 && t[0] == '0' && (t[1] == 'x' || t[1] == 'X')) {
            *out = static_cast<double>(std::stoull(t, &used, 16));
        } else {
            *out = std::stod(t, &used);
        }
        return used == t.size();
    } catch (...) {
        return false;
    }
}

} // namespace

const char* ScreenName(Screen s) {
    const int i = static_cast<int>(s);
    return i >= 0 && i < static_cast<int>(Screen::Count) ? kNames[i] : "unknown";
}

std::optional<Screen> ScreenFromName(const std::string& name) {
    for (int i = 0; i < static_cast<int>(Screen::Count); ++i) {
        if (name == kNames[i]) {
            return static_cast<Screen>(i);
        }
    }
    return std::nullopt;
}

bool Config::Configured() const {
    for (const auto& c : screen) {
        if (c.set()) {
            return true;
        }
    }
    return false;
}

bool ParseCond(const std::string& text, Cond* out) {
    const auto parts = Split(Trim(text), ':');
    if (parts.size() != 4 || parts[0].empty() || !KnownType(parts[1]) || !KnownOp(parts[2])) {
        return false;
    }
    double v = 0;
    if (!ParseNumber(parts[3], &v)) {
        return false;
    }
    *out = Cond{true, parts[0], parts[1], parts[2], v};
    return true;
}

bool ParseConds(const std::string& text, Conds* out) {
    Conds c;
    for (const auto& part : Split(text, '&')) {
        Cond one;
        if (!ParseCond(part, &one)) {
            return false;
        }
        c.all.push_back(one);
    }
    *out = c;
    return true;
}

bool ParseConfig(const std::string& text, Config* out, std::string* error) {
    for (const auto& raw : Split(text, ';')) {
        const std::string e = Trim(raw);
        if (e.empty()) {
            continue;
        }
        const size_t eq = e.find('=');
        // "==" inside a cond comes after the key's '=', so the first '=' is the key's.
        if (eq == std::string::npos || eq == 0) {
            *error = "entry without key=value: " + e;
            return false;
        }
        const std::string key = Trim(e.substr(0, eq));
        const std::string val = Trim(e.substr(eq + 1));
        const auto bad = [&](const char* what) {
            *error = std::string(what) + ": " + e;
            return false;
        };
        if (key == "ready" || key == "joined") {
            if (!ParseConds(val, key == "ready" ? &out->ready : &out->joined)) return bad("bad cond");
            continue;
        }
        if (key == "target.menu" || key == "target.fb" || key == "target.online") {
            double n = 0;
            if (!ParseNumber(val, &n) || n < 0 || n > 32) return bad("bad target");
            (key == "target.menu" ? out->target_menu : key == "target.fb" ? out->target_fb : out->target_online) =
                static_cast<int>(n);
            continue;
        }
        const size_t dot = key.find('.');
        const std::string head = dot == std::string::npos ? key : key.substr(0, dot);
        const std::string tail = dot == std::string::npos ? std::string() : key.substr(dot + 1);
        if (dot == std::string::npos) {
            const auto s = ScreenFromName(key);
            if (!s) return bad("unknown screen");
            if (!ParseConds(val, &out->screen[static_cast<size_t>(*s)])) return bad("bad cond");
            continue;
        }
        const auto s = ScreenFromName(tail);
        if (!s) return bad("unknown screen");
        if (head == "ready") {
            if (!ParseConds(val, &out->ready_for[static_cast<size_t>(*s)])) return bad("bad cond");
        } else if (head == "cursor") {
            const auto parts = Split(val, ':');
            if ((parts.size() != 2 && parts.size() != 3) || parts[0].empty() || !KnownType(parts[1])) {
                return bad("bad cursor");
            }
            Cursor cur{true, Trim(parts[0]), Trim(parts[1]), -1};
            if (parts.size() == 3) {
                const std::string r = Trim(parts[2]);
                double k = 0;
                if (r.size() < 4 || r.compare(0, 3, "rev") != 0 || !ParseNumber(r.substr(3), &k) || k < 0 || k > 64) {
                    return bad("bad cursor");
                }
                cur.rev = static_cast<int>(k);
            }
            out->cursor[static_cast<size_t>(*s)] = cur;
        } else {
            return bad("unknown key");
        }
    }
    return true;
}

bool Holds(const Cond& c, const ReadFn& read) {
    if (!c.set) {
        return false;
    }
    const auto v = read(c.spec, c.type);
    return v.has_value() && Compare(*v, c.op, c.value);
}

bool Holds(const Conds& c, const ReadFn& read) {
    if (!c.set()) {
        return false;
    }
    for (const auto& one : c.all) {
        if (!Holds(one, read)) {
            return false;
        }
    }
    return true;
}

Reading Read(const Config& cfg, const ReadFn& read) {
    Reading r;
    for (int i = 0; i < static_cast<int>(Screen::Count); ++i) {
        if (Holds(cfg.screen[i], read)) {
            r.screen = static_cast<Screen>(i);
            break;
        }
    }
    if (r.screen == Screen::Unknown) {
        return r;
    }
    const size_t i = static_cast<size_t>(r.screen);
    const Conds& rc = cfg.ready_for[i].set() ? cfg.ready_for[i] : cfg.ready;
    r.ready = !rc.set() || Holds(rc, read);
    if (cfg.cursor[i].set) {
        if (const auto v = read(cfg.cursor[i].spec, cfg.cursor[i].type)) {
            const int raw = static_cast<int>(*v);
            r.cursor = cfg.cursor[i].rev >= 0 ? cfg.cursor[i].rev - raw : raw;
        }
    }
    if (r.screen == Screen::Charsel && cfg.joined.set()) {
        r.joined = Holds(cfg.joined, read);
    }
    return r;
}

bool OnMenuItem(const Reading& r, int item) {
    return r.screen == Screen::Menu && r.ready && r.cursor.has_value() && *r.cursor == item;
}

} // namespace JStars::Net::MenuProbe
