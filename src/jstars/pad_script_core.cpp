// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "jstars/pad_script_core.h"

#include <sstream>

namespace JStars::PadScript::Core {

bool ParseTime(const std::string& text, Time* out) {
    try {
        size_t used = 0;
        if (!text.empty() && (text[0] == 'f' || text[0] == 'F')) {
            out->frames = true;
            out->value = static_cast<double>(std::stoll(text.substr(1), &used));
            return used == text.size() - 1;
        }
        out->frames = false;
        out->value = std::stod(text, &used);
        return used == text.size();
    } catch (...) {
        return false;
    }
}

namespace {

bool ParseInt(const std::string& text, long long* out) {
    try {
        size_t used = 0;
        *out = std::stoll(text, &used, 0);
        return used == text.size();
    } catch (...) {
        return false;
    }
}

bool KnownType(const std::string& t) {
    return t == "u8" || t == "u16" || t == "u32" || t == "s32" || t == "f32" || t == "eoff";
}

bool KnownOp(const std::string& op) {
    return op == "==" || op == "!=" || op == "<" || op == ">" || op == "<=" || op == ">=";
}

} // namespace

bool Compare(double v, const std::string& op, double value) {
    if (op == "==") return v == value;
    if (op == "!=") return v != value;
    if (op == "<") return v < value;
    if (op == ">") return v > value;
    if (op == "<=") return v <= value;
    if (op == ">=") return v >= value;
    return false;
}

bool ParseGate(const std::vector<std::string>& words_in, Gate* out, std::string* error) {
    *out = Gate{};
    std::vector<std::string> words = words_in;
    // Trailing "max <N>".
    if (words.size() >= 2 && words[words.size() - 2] == "max") {
        long long n = 0;
        if (!ParseInt(words.back(), &n) || n < 0) {
            *error = "max needs a frame count";
            return false;
        }
        out->max_wait = n;
        words.resize(words.size() - 2);
    }
    if (words.empty()) {
        out->kind = GateKind::Plain;
        return true;
    }
    const std::string& k = words[0];
    if (k == "now" && words.size() == 1) {
        out->kind = GateKind::Now;
        return true;
    }
    if (k == "quiet") {
        long long n = 0;
        if (words.size() != 2 || !ParseInt(words[1], &n) || n < 1) {
            *error = "quiet needs a boundary count >= 1";
            return false;
        }
        out->kind = GateKind::Quiet;
        out->quiet = static_cast<int>(n);
        return true;
    }
    if (k == "fight" && words.size() == 1) {
        out->kind = GateKind::When;
        out->spec = kFightSpec;
        out->type = "u32";
        out->op = ">=";
        out->value = 1;
        return true;
    }
    if (k == "screen") {
        // "screen <name>": the menu probe (net/menu_probe.h) reads that screen and it takes input.
        if (words.size() != 2 || words[1].empty()) {
            *error = "screen needs a name (title press save menu fb charsel)";
            return false;
        }
        out->kind = GateKind::When;
        out->spec = std::string(kScreenSpecPrefix) + words[1];
        out->type = "u8";
        out->op = "==";
        out->value = 1;
        return true;
    }
    if (k == "when") {
        if (words.size() != 5 || !KnownType(words[2]) || !KnownOp(words[3])) {
            *error = "when needs <spec> <u8|u16|u32|s32|f32|eoff> <op> <value>";
            return false;
        }
        try {
            size_t used = 0;
            out->value = std::stod(words[4], &used);
            if (used != words[4].size()) {
                throw 0;
            }
        } catch (...) {
            *error = "when: bad value";
            return false;
        }
        out->kind = GateKind::When;
        out->spec = words[1];
        out->type = words[2];
        out->op = words[3];
        return true;
    }
    *error = "unknown gate '" + k + "' (now | quiet <N> | when ... | fight | screen <name> [max <N>])";
    return false;
}

std::string Gate::Describe() const {
    std::ostringstream s;
    switch (kind) {
    case GateKind::Plain:
        s << "plain";
        break;
    case GateKind::Now:
        s << "now";
        break;
    case GateKind::Quiet:
        s << "quiet " << quiet;
        break;
    case GateKind::When:
        s << "when " << spec << ' ' << type << ' ' << op << ' ' << value;
        break;
    }
    if (max_wait >= 0) {
        s << " max " << max_wait;
    }
    return s.str();
}

GateResult Arm(Segment& s, std::uint64_t frame, std::uint64_t reads) {
    s.armed = true;
    s.armed_frame = frame;
    s.last_reads = reads;
    s.last_read_frame = frame;
    s.read_seen = false;
    if (s.gate.kind == GateKind::Now || s.gate.kind == GateKind::Plain) {
        s.fired = true;
        s.zero = frame;
        return GateResult::Fired;
    }
    return GateResult::Wait;
}

GateResult Poll(Segment& s, std::uint64_t frame, std::uint64_t reads, std::optional<double> watched) {
    if (!s.armed || s.fired) {
        return GateResult::Wait;
    }
    switch (s.gate.kind) {
    case GateKind::Quiet:
        if (reads != s.last_reads) {
            s.last_reads = reads;
            s.last_read_frame = frame;
            s.read_seen = true;
        } else if (s.read_seen && frame >= s.last_read_frame + static_cast<std::uint64_t>(s.gate.quiet)) {
            s.fired = true;
            s.zero = frame;
            return GateResult::Fired;
        }
        break;
    case GateKind::When:
        if (watched && Compare(*watched, s.gate.op, s.gate.value)) {
            s.fired = true;
            s.zero = frame + 1;
            return GateResult::Fired;
        }
        break;
    default:
        break;
    }
    if (s.gate.max_wait >= 0 && frame >= s.armed_frame + static_cast<std::uint64_t>(s.gate.max_wait)) {
        s.fired = true;
        s.timed_out = true;
        s.zero = frame;
        return GateResult::TimedOut;
    }
    return GateResult::Wait;
}

std::optional<std::uint64_t> FramesSince(const std::vector<Segment>& segs, int index, std::uint64_t frame) {
    if (index < 0 || index >= static_cast<int>(segs.size())) {
        return std::nullopt;
    }
    const Segment& s = segs[index];
    if (!s.fired || frame < s.zero) {
        return std::nullopt;
    }
    return frame - s.zero;
}

bool Superseded(const std::vector<Segment>& segs, int index) {
    for (int j = index + 1; j < static_cast<int>(segs.size()); ++j) {
        if (segs[j].fired) {
            return true;
        }
    }
    return false;
}

} // namespace JStars::PadScript::Core
