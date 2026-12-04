// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Late input sampling, pure part (no SDL, no emulator; host-tested by src/jstars/tests/late_input_test.cpp).
//
// JSTARS_LATE_INPUT=1 samples the host controllers when the game reads the pad (scePadRead/scePadReadState) instead
// of applying SDL gamepad events on the window thread whenever it pumps. The values the game gets are the same
// (they go through the same input bindings, deadzones and libScePad conversion); they are only fresher.
//
//   Differ  turns the current button/axis state of each slot's SDL gamepad into the change events SDL would have
//           sent since the previous sample (same order every time, so the result is deterministic): when the slot's
//           gamepad changes or goes away, the old one is first recentered (held buttons up, axes to 0) like SDL does
//           for a removed joystick, then the new one is diffed from neutral.
//   Gate    one sample per burst of reads: reads within `reuse_us` of the last sample reuse it, so the pads the game
//           reads in one frame all see one consistent sample.
#pragma once

#include <array>
#include <cstdint>
#include <vector>

namespace Input::LateInput {

// SDL3 counts (SDL_GAMEPAD_BUTTON_COUNT / SDL_GAMEPAD_AXIS_COUNT); checked against SDL in late_input.cpp.
constexpr int kButtons = 26;
constexpr int kAxes = 6;
constexpr int kSlots = 5; // GameControllers holds 5 controllers

struct PadSample {
    const void* pad = nullptr; // the slot's SDL_Gamepad* (identity only); nullptr = no gamepad in this slot
    std::array<bool, kButtons> buttons{};
    std::array<int16_t, kAxes> axes{};
};

struct Change {
    enum class Kind : uint8_t { Button, Axis };
    int slot;
    Kind kind;
    int index;   // SDL_GamepadButton / SDL_GamepadAxis
    bool down;   // Button
    int16_t value; // Axis (raw SDL value, -32768..32767)
};

class Differ {
public:
    // Appends to `out` the changes from the previous sample of `slot` to `now`.
    void Diff(int slot, const PadSample& now, std::vector<Change>& out);
    // Forget all slots (next Diff starts from neutral).
    void Reset();

private:
    std::array<PadSample, kSlots> last_{};
};

class Gate {
public:
    explicit Gate(uint64_t reuse_us = 2000) : reuse_us_(reuse_us) {}
    // True if a new sample should be taken at `now_us` (then it records `now_us` as the sample time).
    bool ShouldSample(uint64_t now_us);
    uint64_t SampleTime() const {
        return sample_us_;
    }
    uint64_t ReuseUs() const {
        return reuse_us_;
    }

private:
    uint64_t reuse_us_;
    uint64_t sample_us_ = 0;
    bool have_ = false;
};

// JSTARS_LATE_INPUT parsing: "1"/"on"/"true" = on; anything else (or unset) = off.
bool ParseEnabled(const char* value);
// JSTARS_LATE_INPUT_REUSE_US: 0..33000, default 2000 on unset/invalid.
uint64_t ParseReuseUs(const char* value);

} // namespace Input::LateInput
