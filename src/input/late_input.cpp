// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

#include <SDL3/SDL.h>

#include "common/logging/log.h"
#include "core/libraries/kernel/time.h"
#include "imgui/renderer/imgui_core.h"
#include "input/controller.h"
#include "input/input_handler.h"
#include "input/late_input.h"
#include "input/late_input_core.h"

namespace Input::LateInput {

static_assert(kButtons == SDL_GAMEPAD_BUTTON_COUNT, "late_input_core.h kButtons != SDL_GAMEPAD_BUTTON_COUNT");
static_assert(kAxes == SDL_GAMEPAD_AXIS_COUNT, "late_input_core.h kAxes != SDL_GAMEPAD_AXIS_COUNT");

namespace {

struct Sampler {
    std::mutex mutex;
    Gate gate{ParseReuseUs(std::getenv("JSTARS_LATE_INPUT_REUSE_US"))};
    Differ differ;
    std::vector<Change> changes;
};

Sampler& Get() {
    static Sampler s;
    return s;
}

double SteadyAbsMs() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// SDL event timestamp (SDL_GetTicksNS clock) -> steady clock ms (both QueryPerformanceCounter on Windows).
double SdlToAbsMs(u64 sdl_ns) {
    const u64 now_ns = SDL_GetTicksNS();
    const double back_ms = now_ns >= sdl_ns ? double(now_ns - sdl_ns) / 1e6 : 0.0;
    return SteadyAbsMs() - back_ms;
}

struct EdgeLog {
    std::mutex mutex;
    std::FILE* file = nullptr;
    EdgeLog() {
        const char* path = std::getenv("JSTARS_INPUT_EDGE_LOG");
        if (path == nullptr || *path == '\0' || std::strcmp(path, "0") == 0) {
            return;
        }
        file = std::fopen(path, "w");
        if (file == nullptr) {
            LOG_ERROR(Input, "jstars input edge log: cannot open {}", path);
            return;
        }
        std::fprintf(file, "kind,id,index,value,sdl_abs_ms,logged_abs_ms\n");
        std::fflush(file);
        LOG_INFO(Input, "jstars input edge log: {}", path);
    }
    void Row(const char* kind, long long id, int index, int value, double sdl_abs_ms) {
        if (file == nullptr) {
            return;
        }
        std::lock_guard lock{mutex};
        std::fprintf(file, "%s,%lld,%d,%d,%.3f,%.3f\n", kind, id, index, value, sdl_abs_ms, SteadyAbsMs());
        std::fflush(file);
    }
};

EdgeLog& Log() {
    static EdgeLog l;
    return l;
}

} // namespace

bool EdgeLogEnabled() {
    return Log().file != nullptr;
}

void LogAppliedEvent(int slot, const SDL_Event& e) {
    if (!EdgeLogEnabled()) {
        return;
    }
    if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || e.type == SDL_EVENT_GAMEPAD_BUTTON_UP) {
        Log().Row("applied", slot, e.gbutton.button, e.gbutton.down ? 1 : 0, SdlToAbsMs(e.common.timestamp));
    }
}

void LogHostEvent(const SDL_Event& e) {
    if (!EdgeLogEnabled()) {
        return;
    }
    switch (e.type) {
    case SDL_EVENT_JOYSTICK_BUTTON_DOWN:
    case SDL_EVENT_JOYSTICK_BUTTON_UP:
        Log().Row("host_button", e.jbutton.which, e.jbutton.button, e.jbutton.down ? 1 : 0,
                  SdlToAbsMs(e.common.timestamp));
        break;
    case SDL_EVENT_JOYSTICK_HAT_MOTION:
        Log().Row("host_hat", e.jhat.which, e.jhat.hat, e.jhat.value, SdlToAbsMs(e.common.timestamp));
        break;
    default:
        break;
    }
}

bool Enabled() {
    static const bool on = ParseEnabled(std::getenv("JSTARS_LATE_INPUT"));
    return on;
}

void ConfigureEvents() {
    if (!Enabled()) {
        return;
    }
    // The sampler owns gamepad buttons and axes. Without these events SDL still updates the joystick state (the
    // window thread keeps pumping it every ~1 ms, and the sampler updates it at the read); it only stops queueing
    // events, so the window thread is not woken for them and cannot apply an older value after a newer sample.
    // Hot-plug (GAMEPAD_ADDED/REMOVED), touchpad and sensor events stay on.
    for (const SDL_EventType type :
         {SDL_EVENT_GAMEPAD_BUTTON_DOWN, SDL_EVENT_GAMEPAD_BUTTON_UP, SDL_EVENT_GAMEPAD_AXIS_MOTION}) {
        SDL_SetEventEnabled(type, false);
    }
    // The raw joystick events are not used by the emulator; they stay on only for the edge log's host timestamps.
    SDL_SetEventEnabled(SDL_EVENT_JOYSTICK_AXIS_MOTION, false);
    SDL_SetEventEnabled(SDL_EVENT_JOYSTICK_BALL_MOTION, false);
    if (!EdgeLogEnabled()) {
        SDL_SetEventEnabled(SDL_EVENT_JOYSTICK_BUTTON_DOWN, false);
        SDL_SetEventEnabled(SDL_EVENT_JOYSTICK_BUTTON_UP, false);
        SDL_SetEventEnabled(SDL_EVENT_JOYSTICK_HAT_MOTION, false);
    }
    LOG_INFO(Input,
             "jstars late input: on (controllers sampled at the pad read, reuse window {} us, no 4 ms "
             "polling timers)",
             Get().gate.ReuseUs());
}

void ApplyGamepadButton(GameControllers& controllers, int slot, int sdl_button, bool down) {
    // Same as WindowSDL::OnGamepadEvent for a button event of the gamepad in controller slot `slot`
    // (GetGamepadIndexFromJoystickId == slot, so InputBinding::GetInputEventFromSDLEvent uses gamepad slot + 1).
    if (sdl_button == SDL_GAMEPAD_BUTTON_TOUCHPAD) {
        // The touchpad button is not rebindable (it would break touchpad handling).
        controllers[slot]->Button(Libraries::Pad::OrbisPadButtonDataOffset::TouchPad, down);
        return;
    }
    const InputEvent event({InputType::Controller, static_cast<u32>(sdl_button), static_cast<u8>(slot + 1)}, down,
                           0);
    if (UpdatePressedKeys(event)) {
        ActivateOutputsFromInputs();
    }
}

void ApplyGamepadAxis(int slot, int sdl_axis, s16 value) {
    // Same as InputBinding::GetInputEventFromSDLEvent for SDL_EVENT_GAMEPAD_AXIS_MOTION.
    const InputEvent event({InputType::Axis, static_cast<u32>(sdl_axis), static_cast<u8>(slot + 1)}, true,
                           static_cast<s8>(value / 256));
    if (UpdatePressedKeys(event)) {
        ActivateOutputsFromInputs();
    }
}

u64 SampleForRead(GameControllers& controllers) {
    if (!Enabled()) {
        return 0;
    }
    auto& s = Get();
    std::lock_guard lock{s.mutex};
    const u64 now = Libraries::Kernel::sceKernelGetProcessTime();
    if (!s.gate.ShouldSample(now)) {
        return s.gate.SampleTime();
    }
    // Pull the newest reports from the OS (XInputGetState / HIDAPI reads / ...). SDL documents this as safe from
    // any thread; it takes SDL's joystick lock.
    SDL_UpdateJoysticks();

    std::lock_guard input_lock{InputLock()};
    s.changes.clear();
    for (int slot = 0; slot < kSlots; ++slot) {
        PadSample sample;
        SDL_Gamepad* pad = controllers[slot]->m_sdl_gamepad;
        sample.pad = pad;
        if (pad != nullptr) {
            for (int b = 0; b < kButtons; ++b) {
                sample.buttons[b] = SDL_GetGamepadButton(pad, static_cast<SDL_GamepadButton>(b));
            }
            for (int a = 0; a < kAxes; ++a) {
                sample.axes[a] = SDL_GetGamepadAxis(pad, static_cast<SDL_GamepadAxis>(a));
            }
        }
        s.differ.Diff(slot, sample, s.changes);
    }
    if (s.changes.empty()) {
        return now;
    }
    // ImGui::Core::ProcessEvent drops gamepad events while an ImGui window has gamepad navigation (and gamepad
    // input is not force-captured); the changes are dropped the same way here.
    if (!ImGui::Core::IsGamepadInputCaptured() && ImGui::Core::NavTakesGamepad()) {
        return now;
    }
    const double sample_abs_ms = EdgeLogEnabled() ? SteadyAbsMs() : 0.0;
    for (const Change& c : s.changes) {
        if (c.kind == Change::Kind::Button) {
            if (EdgeLogEnabled()) {
                Log().Row("applied", c.slot, c.index, c.down ? 1 : 0, sample_abs_ms);
            }
            ApplyGamepadButton(controllers, c.slot, c.index, c.down);
        } else {
            ApplyGamepadAxis(c.slot, c.index, c.value);
        }
    }
    return now;
}

} // namespace Input::LateInput
