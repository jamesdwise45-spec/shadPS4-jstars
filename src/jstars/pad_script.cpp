// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "common/logging/log.h"
#include "core/libraries/pad/pad.h"
#include "jstars/pad_script.h"

namespace JStars::PadScript {

namespace {

using Libraries::Pad::OrbisPadButtonDataOffset;

struct Step {
    double start;
    double end;
    int pad;
    u32 buttons;
    std::optional<std::pair<u8, u8>> stick;
    bool announced = false;
};

// Test-runner markers: "<t> MARK <name>" and "<t> END". When the script clock passes t the
// name is appended to the file in JSTARS_MARK_FILE (flushed at once) so an outside runner can
// take a screenshot or stop the run without guessing at timings.
struct Mark {
    double at;
    std::string name;
    bool fired = false;
};

struct Script {
    std::vector<Step> steps;
    std::vector<Mark> marks;
    std::ofstream mark_out;
    std::chrono::steady_clock::time_point t0{};
    bool started = false;
    std::unordered_map<s32, int> pad_of_handle;
    int next_pad = 1;
    std::mutex mutex;
};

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
    while (std::getline(in, line)) {
        ++line_no;
        if (line.empty() || line[0] == '#') {
            continue;
        }
        {
            std::istringstream ms(line);
            double at = 0;
            std::string kind, name;
            if (ms >> at >> kind && (kind == "MARK" || kind == "END")) {
                if (kind == "END") {
                    name = "END";
                } else if (!(ms >> name)) {
                    LOG_ERROR(Lib_Pad, "jstars pad script: MARK without name on line {}", line_no);
                    continue;
                }
                script->marks.push_back({at, name});
                continue;
            }
        }
        std::istringstream ss(line);
        double start = 0, duration = 0;
        int pad = 0;
        std::string buttons;
        if (!(ss >> start >> duration >> pad >> buttons) || pad < 1 || pad > 4) {
            LOG_ERROR(Lib_Pad, "jstars pad script: bad line {}: {}", line_no, line);
            continue;
        }
        Step step{start, start + duration, pad, 0, std::nullopt};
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
        int lx = -1, ly = -1;
        if (ss >> lx >> ly && lx >= 0 && lx <= 255 && ly >= 0 && ly <= 255) {
            step.stick = std::make_pair(static_cast<u8>(lx), static_cast<u8>(ly));
        }
        script->steps.push_back(step);
    }
    if (const char* mark_path = std::getenv("JSTARS_MARK_FILE"); mark_path && *mark_path) {
        script->mark_out.open(mark_path, std::ios::out | std::ios::trunc);
    }
    LOG_INFO(Lib_Pad, "jstars pad script: {} steps, {} marks loaded from {}", script->steps.size(),
             script->marks.size(), path);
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

    for (auto& mark : script->marks) {
        if (mark.fired || t < mark.at) {
            continue;
        }
        mark.fired = true;
        LOG_INFO(Lib_Pad, "jstars pad script: t={:.2f}s mark {}", t, mark.name);
        if (script->mark_out.is_open()) {
            script->mark_out << mark.name << ' ' << t << std::endl;
        }
    }

    u32 buttons = 0;
    std::optional<std::pair<u8, u8>> stick;
    for (auto& step : script->steps) {
        if (step.pad != pad || t < step.start || t >= step.end) {
            continue;
        }
        if (!step.announced) {
            step.announced = true;
            LOG_INFO(Lib_Pad, "jstars pad script: t={:.2f}s pad {} buttons {:#x}", t, pad,
                     step.buttons);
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
}

} // namespace JStars::PadScript
