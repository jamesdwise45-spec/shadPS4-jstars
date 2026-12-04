// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <chrono>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "common/logging/log.h"
#include "core/libraries/pad/pad.h"
#include "jstars/pad_script.h"
#include "jstars/frame_clock.h"
#include "jstars/latency_probe.h"
#include "jstars/m0/m0.h"
#include "jstars/telemetry.h"
#include "video_core/renderdoc.h"

namespace JStars::PadScript {

namespace {

using Libraries::Pad::OrbisPadButtonDataOffset;

// A time is seconds since the first pad read ("12.5"), or gameplay frames since FRAMEZERO
// ("f120"). Frame times need the frame clock (JSTARS_FRAME_LOG) and stay inactive until a
// FRAMEZERO line fires. For a step whose start is a frame time the duration is in frames too.
struct Time {
    double value = 0;
    bool frames = false;
};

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

struct Step {
    Time start;
    double length;
    int pad;
    u32 buttons;
    std::optional<std::pair<u8, u8>> stick;
    bool announced = false;
    bool probe = false; // "probe": a tagged press for the latency probe
};

// Test-runner markers: "<t> MARK <name>", "<t> END" and "<t> FRAMEZERO". When the script clock
// passes t the name is appended to the file in JSTARS_MARK_FILE (flushed at once) so an outside
// runner can take a screenshot or stop the run without guessing at timings. FRAMEZERO also sets
// frame 0 for frame times to the current gameplay frame.
struct Mark {
    Time at;
    std::string name;
    bool fired = false;
    bool dump = false;
    bool window = false;
};

// One pad's input on one gameplay frame (frames since FRAMEZERO). inputs.bin is the 8-byte
// header "JSIN" + u32 version 1, then these 16-byte records in frame order.
struct InputRecord {
    s32 frame;
    u8 pad;
    u8 reserved[3];
    u32 buttons;
    u8 lx, ly, rx, ry;
};
static_assert(sizeof(InputRecord) == 16);

struct Script {
    std::vector<Step> steps;
    std::vector<Mark> marks;
    std::ofstream mark_out;
    std::chrono::steady_clock::time_point t0{};
    bool started = false;
    bool has_frame_times = false;
    std::optional<u64> frame_zero;
    // With JSTARS_ZERO_WATCH set, FRAMEZERO only arms; the M0 probes set frame 0 when the
    // watched guest value says the fight has started (ZeroNow).
    bool zero_watch = false;
    bool zero_armed = false;
    std::unordered_map<s32, int> pad_of_handle;
    int next_pad = 1;
    std::mutex mutex;
    // Frame-indexed input log (JSTARS_INPUT_LOG) and replay (JSTARS_INPUT_REPLAY).
    std::FILE* input_log = nullptr;
    std::array<s64, 5> logged_frame{-1, -1, -1, -1, -1};
    std::map<std::pair<s64, int>, InputRecord> replay;
    s64 replay_last = -1;
};

// True once the clock (seconds or frames since FRAMEZERO) has reached `at`.
bool Reached(const Time& at, double t, std::optional<u64> f) {
    if (!at.frames) {
        return t >= at.value;
    }
    return f.has_value() && static_cast<double>(*f) >= at.value;
}

u32 ButtonBit(const std::string& name) {
    static const std::unordered_map<std::string, OrbisPadButtonDataOffset> map{
        {"CROSS", OrbisPadButtonDataOffset::Cross},
        {"CIRCLE", OrbisPadButtonDataOffset::Circle},
        {"SQUARE", OrbisPadButtonDataOffset::Square},
        {"TRIANGLE", OrbisPadButtonDataOffset::Triangle},
        {"L1", OrbisPadButtonDataOffset::L1},
        {"R1", OrbisPadButtonDataOffset::R1},
        {"L2", OrbisPadButtonDataOffset::L2},
        {"R2", OrbisPadButtonDataOffset::R2},
        {"L3", OrbisPadButtonDataOffset::L3},
        {"R3", OrbisPadButtonDataOffset::R3},
        {"OPTIONS", OrbisPadButtonDataOffset::Options},
        {"UP", OrbisPadButtonDataOffset::Up},
        {"DOWN", OrbisPadButtonDataOffset::Down},
        {"LEFT", OrbisPadButtonDataOffset::Left},
        {"RIGHT", OrbisPadButtonDataOffset::Right},
        {"TOUCHPAD", OrbisPadButtonDataOffset::TouchPad},
    };
    const auto it = map.find(name);
    return it == map.end() ? 0u : static_cast<u32>(it->second);
}

} // namespace

u32 ParseButtons(const std::string& names) {
    u32 bits = 0;
    std::istringstream bs(names);
    std::string name;
    while (std::getline(bs, name, '+')) {
        bits |= ButtonBit(name);
    }
    return bits;
}

namespace {

Script* Load() {
    const char* path = std::getenv("JSTARS_PAD_SCRIPT");
    if (path == nullptr || *path == '\0') {
        return nullptr;
    }
    std::ifstream in(path);
    if (!in) {
        LOG_ERROR(Lib_Pad, "jstars pad script: cannot open {}", path);
        return nullptr;
    }
    auto* script = new Script();
    std::string line;
    int line_no = 0;
    u32 probe_buttons = 0;
    int probe_steps = 0;
    while (std::getline(in, line)) {
        ++line_no;
        if (line.empty() || line[0] == '#') {
            continue;
        }
        {
            std::istringstream ms(line);
            std::string at_text, kind, name;
            Time at;
            if (ms >> at_text >> kind &&
                (kind == "MARK" || kind == "END" || kind == "FRAMEZERO")) {
                if (!ParseTime(at_text, &at)) {
                    LOG_ERROR(Lib_Pad, "jstars pad script: bad time on line {}: {}", line_no,
                              line);
                    continue;
                }
                if (kind != "MARK") {
                    name = kind;
                } else if (!(ms >> name)) {
                    LOG_ERROR(Lib_Pad, "jstars pad script: MARK without name on line {}", line_no);
                    continue;
                }
                script->has_frame_times |= at.frames;
                Mark mark{at, name};
                for (std::string word; ms >> word;) {
                    mark.dump |= word == "dump";
                    mark.window |= word == "window";
                }
                script->marks.push_back(mark);
                continue;
            }
        }
        std::istringstream ss(line);
        std::string start_text, duration_text;
        Time start, duration;
        int pad = 0;
        std::string buttons;
        if (!(ss >> start_text >> duration_text >> pad >> buttons) ||
            !ParseTime(start_text, &start) || !ParseTime(duration_text, &duration) || pad < 1 ||
            pad > 4) {
            LOG_ERROR(Lib_Pad, "jstars pad script: bad line {}: {}", line_no, line);
            continue;
        }
        script->has_frame_times |= start.frames;
        Step step{start, duration.value, pad, 0, std::nullopt};
        if (buttons != "-") {
            std::istringstream bs(buttons);
            std::string name;
            while (std::getline(bs, name, '+')) {
                const u32 bit = ButtonBit(name);
                if (bit == 0) {
                    LOG_ERROR(Lib_Pad, "jstars pad script: unknown button {} on line {}", name,
                              line_no);
                }
                step.buttons |= bit;
            }
        }
        // Optional "lx ly" stick, optional word "probe" (latency probe press).
        std::vector<std::string> rest;
        for (std::string word; ss >> word;) {
            if (word == "probe") {
                step.probe = true;
            } else {
                rest.push_back(word);
            }
        }
        if (rest.size() >= 2) {
            int lx = -1, ly = -1;
            try {
                lx = std::stoi(rest[0]);
                ly = std::stoi(rest[1]);
            } catch (...) {
            }
            if (lx >= 0 && lx <= 255 && ly >= 0 && ly <= 255) {
                step.stick = std::make_pair(static_cast<u8>(lx), static_cast<u8>(ly));
            }
        }
        if (step.probe) {
            probe_buttons |= step.buttons;
            ++probe_steps;
        }
        script->steps.push_back(step);
    }
    JStars::LatencyProbe::OnScriptLoaded(probe_steps, probe_buttons);
    if (const char* mark_path = std::getenv("JSTARS_MARK_FILE"); mark_path && *mark_path) {
        script->mark_out.open(mark_path, std::ios::out | std::ios::trunc);
    }
    LOG_INFO(Lib_Pad, "jstars pad script: {} steps, {} marks loaded from {}", script->steps.size(),
             script->marks.size(), path);
    if (const char* w = std::getenv("JSTARS_ZERO_WATCH"); w && *w) {
        script->zero_watch = true;
    }
    if (const char* log_path = std::getenv("JSTARS_INPUT_LOG"); log_path && *log_path) {
        script->input_log = std::fopen(log_path, "wb");
        if (script->input_log != nullptr) {
            const char magic[8] = {'J', 'S', 'I', 'N', 1, 0, 0, 0};
            std::fwrite(magic, 1, sizeof(magic), script->input_log);
            LOG_INFO(Lib_Pad, "jstars pad script: recording frame inputs to {}", log_path);
        }
    }
    if (const char* rp = std::getenv("JSTARS_INPUT_REPLAY"); rp && *rp) {
        if (std::FILE* f = std::fopen(rp, "rb")) {
            char magic[8]{};
            if (std::fread(magic, 1, 8, f) == 8 && std::memcmp(magic, "JSIN", 4) == 0) {
                InputRecord r;
                while (std::fread(&r, sizeof(r), 1, f) == 1) {
                    script->replay[{r.frame, r.pad}] = r;
                    script->replay_last = std::max<s64>(script->replay_last, r.frame);
                }
            }
            std::fclose(f);
            LOG_INFO(Lib_Pad, "jstars pad script: replaying {} frame inputs (to frame {}) from {}",
                     script->replay.size(), script->replay_last, rp);
        } else {
            LOG_ERROR(Lib_Pad, "jstars pad script: cannot open replay {}", rp);
        }
    }
    if (script->has_frame_times && !JStars::FrameClock::Enabled()) {
        LOG_ERROR(Lib_Pad, "jstars pad script: frame times (f<N>) need JSTARS_FRAME_LOG set; "
                           "those lines will never fire");
    }
    return script;
}

Script* Get() {
    static Script* script = Load();
    return script;
}

} // namespace

bool Enabled() {
    return Get() != nullptr;
}

void Apply(s32 handle, Libraries::Pad::OrbisPadData* data, int num) {
    Script* script = Get();
    if (script == nullptr || data == nullptr || num <= 0) {
        return;
    }
    std::scoped_lock lock{script->mutex};
    const auto now = std::chrono::steady_clock::now();
    if (!script->started) {
        script->started = true;
        script->t0 = now;
    }
    auto [it, inserted] = script->pad_of_handle.try_emplace(handle, script->next_pad);
    if (inserted) {
        LOG_INFO(Lib_Pad, "jstars pad script: handle {} is pad {}", handle, it->second);
        ++script->next_pad;
    }
    const int pad = it->second;
    const double t = std::chrono::duration<double>(now - script->t0).count();
    const u64 clock_frame = JStars::FrameClock::Frame();
    const auto frames_since_zero = [&]() -> std::optional<u64> {
        if (!script->frame_zero || clock_frame < *script->frame_zero) {
            return std::nullopt;
        }
        return clock_frame - *script->frame_zero;
    };

    for (auto& mark : script->marks) {
        if (mark.fired || !Reached(mark.at, t, frames_since_zero())) {
            continue;
        }
        mark.fired = true;
        if (mark.name == "FRAMEZERO") {
            if (script->zero_watch) {
                script->zero_armed = true;
            } else {
                script->frame_zero = clock_frame;
            }
        }
        LOG_INFO(Lib_Pad, "jstars pad script: t={:.2f}s frame {} mark {}", t, clock_frame,
                 mark.name);
        JStars::Telemetry::OnMark(mark.name.c_str());
        JStars::FrameClock::OnMark(mark.name.c_str());
        if (script->mark_out.is_open()) {
            script->mark_out << mark.name << ' ' << t << std::endl;
        }
        if (mark.dump || mark.window) {
            JStars::M0::OnScriptMark(mark.name.c_str(), mark.dump, mark.window);
        }
        // JSTARS_MARK_SHOTS=1: the presenter's game-only screenshot (guest output before host
        // scaling) at every mark, for runs where window captures come out black.
        static const bool mark_shots = [] {
            const char* v = std::getenv("JSTARS_MARK_SHOTS");
            return v != nullptr && *v != '\0' && std::string_view(v) != "0";
        }();
        if (mark_shots && mark.name != "FRAMEZERO" && mark.name != "END") {
            VideoCore::RequestScreenshot(VideoCore::ScreenshotRequest::GameOnly);
            LOG_INFO(Lib_Pad, "jstars pad script: game-only shot requested for mark {}", mark.name);
        }
    }

    const auto f = frames_since_zero();
    u32 buttons = 0;
    std::optional<std::pair<u8, u8>> stick;
    for (auto& step : script->steps) {
        if (step.pad != pad) {
            continue;
        }
        const double now_value = step.start.frames ? (f ? static_cast<double>(*f) : -1.0) : t;
        if (step.start.frames && !f) {
            continue;
        }
        if (now_value < step.start.value || now_value >= step.start.value + step.length) {
            continue;
        }
        if (!step.announced) {
            step.announced = true;
            LOG_INFO(Lib_Pad, "jstars pad script: t={:.2f}s pad {} buttons {:#x}", t, pad,
                     step.buttons);
            if (step.probe && step.buttons != 0) {
                JStars::LatencyProbe::OnScriptPress(pad, step.buttons);
            }
        }
        buttons |= step.buttons;
        if (step.stick) {
            stick = step.stick;
        }
    }
    for (int i = 0; i < num; ++i) {
        data[i].buttons = static_cast<OrbisPadButtonDataOffset>(
            static_cast<u32>(data[i].buttons) | buttons);
        if (stick) {
            data[i].leftStick.x = stick->first;
            data[i].leftStick.y = stick->second;
        }
        data[i].connected = true;
    }
    // Frame-indexed replay replaces the whole input from FRAMEZERO on (neutral after the log).
    if (f && !script->replay.empty()) {
        const auto rit = script->replay.find({static_cast<s64>(*f), pad});
        InputRecord r{};
        r.lx = r.ly = r.rx = r.ry = 128;
        if (rit != script->replay.end()) {
            r = rit->second;
        }
        for (int i = 0; i < num; ++i) {
            data[i].buttons = static_cast<OrbisPadButtonDataOffset>(r.buttons);
            data[i].leftStick.x = r.lx;
            data[i].leftStick.y = r.ly;
            data[i].rightStick.x = r.rx;
            data[i].rightStick.y = r.ry;
        }
    }
    if (f && script->input_log != nullptr && pad >= 1 && pad <= 4 &&
        script->logged_frame[pad] != static_cast<s64>(*f)) {
        script->logged_frame[pad] = static_cast<s64>(*f);
        const auto& d = data[num - 1];
        InputRecord r{};
        r.frame = static_cast<s32>(*f);
        r.pad = static_cast<u8>(pad);
        r.buttons = static_cast<u32>(d.buttons);
        r.lx = d.leftStick.x;
        r.ly = d.leftStick.y;
        r.rx = d.rightStick.x;
        r.ry = d.rightStick.y;
        std::fwrite(&r, sizeof(r), 1, script->input_log);
        if ((*f % 30) == 0) {
            std::fflush(script->input_log);
        }
    }
}

void PauseClock(double seconds) {
    Script* script = Get();
    if (script == nullptr || seconds <= 0.0) {
        return;
    }
    std::scoped_lock lock{script->mutex};
    if (script->started) {
        script->t0 += std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(seconds));
    }
}

s64 FramesSinceZero() {
    Script* script = Get();
    if (script == nullptr) {
        return -1;
    }
    std::scoped_lock lock{script->mutex};
    const u64 frame = JStars::FrameClock::Frame();
    if (!script->frame_zero || frame < *script->frame_zero) {
        return -1;
    }
    return static_cast<s64>(frame - *script->frame_zero);
}

bool ZeroArmed() {
    Script* script = Get();
    if (script == nullptr) {
        return false;
    }
    std::scoped_lock lock{script->mutex};
    return script->zero_armed;
}

void ZeroAtNextFrame() {
    Script* script = Get();
    if (script == nullptr) {
        return;
    }
    std::scoped_lock lock{script->mutex};
    script->zero_armed = false;
    script->frame_zero = JStars::FrameClock::Frame() + 1;
    LOG_INFO(Lib_Pad, "jstars pad script: watch fired, frame 0 = gameplay frame {}",
             *script->frame_zero);
}

} // namespace JStars::PadScript
