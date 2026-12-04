// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cctype>
#include <cstdlib>

#include "jstars/gfx/lowlat.h"

namespace JStars::LowLat {

namespace {

std::string Lower(std::string s) {
    for (char& ch : s) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return s;
}

bool On(const std::string& v) {
    const std::string l = Lower(v);
    return l == "1" || l == "on" || l == "true" || l == "yes";
}

// "<ms>" -> value, "off"/"none"/negative -> -1, unset/junk -> fallback.
double Millis(const std::string& v, double fallback) {
    const std::string l = Lower(v);
    if (l.empty()) {
        return fallback;
    }
    if (l == "off" || l == "none" || l == "no" || l == "false") {
        return -1.0;
    }
    try {
        size_t used = 0;
        const double d = std::stod(l, &used);
        if (used != l.size() || !(d == d) || d > 1000.0) {
            return fallback;
        }
        return d < 0 ? -1.0 : d;
    } catch (...) {
        return fallback;
    }
}

std::string MsName(double v) {
    if (v < 0) {
        return "off";
    }
    std::string s = std::to_string(v);
    s.erase(s.find_last_not_of('0') + 1);
    if (!s.empty() && s.back() == '.') {
        s.pop_back();
    }
    return s;
}

std::uint32_t StockImages(std::uint32_t min_count, std::uint32_t max_count) {
    std::uint32_t n = min_count + 1;
    if (max_count > 0) {
        n = std::min(n, max_count);
    }
    return n;
}

} // namespace

Config Parse(const std::function<std::string(const char*)>& env) {
    Config c;
    c.early = On(env("JSTARS_LOWLAT_EARLY"));
    const std::string pm = Lower(env("JSTARS_LOWLAT_PRESENT"));
    if (pm == "mailbox") {
        c.present_mode = PresentMode::Mailbox;
    } else if (pm == "immediate") {
        c.present_mode = PresentMode::Immediate;
    } else if (pm == "fifo") {
        c.present_mode = PresentMode::Fifo;
    } else if (pm == "fifo_relaxed" || pm == "fiforelaxed") {
        c.present_mode = PresentMode::FifoRelaxed;
    }
    c.pace_margin_ms = Millis(env("JSTARS_LOWLAT_PACE_MARGIN"), c.pace_margin_ms);
    c.pace_lead_ms = Millis(env("JSTARS_LOWLAT_PACE_LEAD"), c.pace_lead_ms);
    if (const std::string pace = Lower(env("JSTARS_LOWLAT_PACE"));
        pace == "0" || pace == "off" || pace == "false" || pace == "no") {
        c.pace_margin_ms = -1.0;
        c.pace_lead_ms = -1.0;
    }
    const std::string im = Lower(env("JSTARS_LOWLAT_IMAGES"));
    if (im == "min" || im == "1") { // "1" = the switch's on value: the minimum
        c.images_min = true;
    } else if (!im.empty() && std::all_of(im.begin(), im.end(), [](char ch) { return ch >= '0' && ch <= '9'; }) &&
               im.size() <= 2) {
        c.images = static_cast<std::uint32_t>(std::stoul(im));
    }
    return c;
}

const Config& Get() {
    static const Config c = Parse([](const char* name) {
        const char* v = std::getenv(name);
        return v != nullptr ? std::string(v) : std::string();
    });
    return c;
}

const char* PresentModeName(PresentMode m) {
    switch (m) {
    case PresentMode::Mailbox:
        return "mailbox";
    case PresentMode::Immediate:
        return "immediate";
    case PresentMode::Fifo:
        return "fifo";
    case PresentMode::FifoRelaxed:
        return "fifo_relaxed";
    case PresentMode::Config:
    default:
        return "config";
    }
}

std::string Describe(const Config& c) {
    std::string s = "early=";
    s += c.early ? "1" : "0";
    s += " present=";
    s += PresentModeName(c.present_mode);
    s += " images=";
    s += c.images_min ? std::string("min") : c.images > 0 ? std::to_string(c.images) : std::string("stock");
    s += " pace=" + MsName(c.pace_margin_ms) + "/" + MsName(c.pace_lead_ms);
    return s;
}

double PacedPresentTime(const Config& c, double ready, double last_present, double last_slot, double period) {
    double t = ready;
    if (period <= 0) {
        return t;
    }
    if (c.pace_margin_ms >= 0 && last_present >= 0) {
        // No sooner than one flip period (minus the margin) after the previous present: a late frame is not followed
        // by a short one.
        t = std::max(t, last_present + period - std::min(c.pace_margin_ms, period));
    }
    if (c.pace_lead_ms >= 0 && last_slot >= 0) {
        // No sooner than LEAD ms before this frame's own slot (last_slot + period): the present keeps a fixed phase
        // ahead of the slot grid, so submit jitter up to (slot - LEAD - ready) does not reach the screen.
        t = std::max(t, last_slot + period - std::min(c.pace_lead_ms, period));
    }
    return t;
}

bool PresentEarly(const Config& c, std::int32_t index, std::size_t queued, bool resim) {
    // A blank flip (-1) keeps the stock path: it is rare (start-up, mode changes) and has no latency to win.
    // A queued request ahead of this one would be shown at its slot after this one: keep the display order.
    return c.early && !resim && index >= 0 && queued == 0;
}

std::uint32_t SwapchainImages(const Config& c, std::uint32_t min_count, std::uint32_t max_count) {
    std::uint32_t n = StockImages(min_count, max_count);
    if (c.images_min) {
        n = min_count;
    } else if (c.images > 0) {
        n = std::max(c.images, min_count);
        if (max_count > 0) {
            n = std::min(n, max_count);
        }
    }
    return std::max<std::uint32_t>(n, 1);
}

std::uint32_t FramePool(std::uint32_t actual, std::uint32_t min_count, std::uint32_t max_count) {
    return std::max(actual, StockImages(min_count, max_count));
}

FrameStage& StageLog::At(std::uint64_t seq) {
    // Usually the newest or one near the front; frames arrive in order.
    for (auto it = pending_.rbegin(); it != pending_.rend(); ++it) {
        if (it->seq == seq) {
            return *it;
        }
        if (it->seq < seq) {
            FrameStage f;
            f.seq = seq;
            return *pending_.insert(it.base(), f);
        }
    }
    FrameStage f;
    f.seq = seq;
    pending_.push_front(f);
    return pending_.front();
}

void StageLog::Submit(std::uint64_t seq, double t) {
    At(seq).submit = t;
}

void StageLog::GpuDone(std::uint64_t seq, double t) {
    At(seq).gpu_done = t;
}

FrameStage& StageLog::Present(std::uint64_t seq, double t, double cpu_ms, std::uint64_t vblank, bool early,
                              double hold_ms) {
    FrameStage& f = At(seq);
    f.hold = hold_ms;
    f.present = t;
    f.present_cpu = cpu_ms;
    f.vblank = vblank;
    f.early = early;
    f.presented = true;
    return f;
}

void StageLog::Slot(std::uint64_t seq, double t) {
    FrameStage& f = At(seq);
    f.slot = t;
    f.slotted = true;
}

std::vector<FrameStage> StageLog::TakeReady() {
    std::vector<FrameStage> out;
    while (!pending_.empty()) {
        const FrameStage& f = pending_.front();
        const bool done = f.presented && f.slotted;
        if (!done && pending_.size() <= kMaxPending) {
            break;
        }
        if (f.presented || done) {
            out.push_back(f);
        }
        // A record with no present that fell out of the window (a flip that was never shown) is dropped: rows are
        // presented frames only, like the stock telemetry.
        pending_.pop_front();
    }
    return out;
}

std::vector<FrameStage> StageLog::TakeAll() {
    std::vector<FrameStage> out;
    for (const FrameStage& f : pending_) {
        if (f.presented) {
            out.push_back(f);
        }
    }
    pending_.clear();
    return out;
}

} // namespace JStars::LowLat
