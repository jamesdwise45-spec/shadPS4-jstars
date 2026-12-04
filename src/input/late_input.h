// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Late input sampling (JSTARS_LATE_INPUT=1, default off). See late_input_core.h for the rules and
// research/INPUT_SAMPLING.md for the measurements.
//
// Off (default): unchanged. The window thread applies SDL gamepad button/axis events when it pumps (about every
// 1-2 ms), and 4 SDL timers at 4 ms refresh each controller's state (axis smoothing, motion, timestamp) and fill
// its sample queue.
// On: gamepad button/axis events are switched off at the SDL level; the pad read calls SDL_UpdateJoysticks() and
// feeds the changes through the same bindings (ApplyGamepadEvent) on the reading thread, once per burst of reads;
// the reading controller is refreshed at the sample time; the 4 polling timers are not started.
// Keyboard, mouse, touchpad, motion sensors, hot-plug: unchanged (window thread).
#pragma once

#include "common/types.h"

union SDL_Event;

namespace Input {
class GameControllers;
}

namespace Input::LateInput {

/// JSTARS_LATE_INPUT=1 (read once).
bool Enabled();

/// Window thread, once after the gamepad subsystem is up: switches gamepad button/axis events off when enabled.
void ConfigureEvents();

/// Pad read: takes a new sample unless one was taken within the reuse window (JSTARS_LATE_INPUT_REUSE_US,
/// default 2000). Returns the sample time (sceKernelGetProcessTime units, us), or 0 when disabled.
u64 SampleForRead(GameControllers& controllers);

/// JSTARS_INPUT_EDGE_LOG=<file.csv> (any mode, off by default): one row per host button edge, for measuring real
/// controller latency next to the latency probe (research/INPUT_SAMPLING.md). Columns:
///   kind,id,index,value,sdl_abs_ms,logged_abs_ms
///   kind host_button / host_hat: SDL read a joystick report with this edge (id = joystick id; sdl_abs_ms = when
///        SDL read it, steady clock like the probe's press_abs_ms / present_abs_ms);
///   kind applied: a gamepad button edge reached the bindings (id = controller slot; sdl_abs_ms = the event's
///        SDL time, or the late-input sample time).
bool EdgeLogEnabled();
/// Window thread: every SDL event, before anything else handles it.
void LogHostEvent(const SDL_Event& event);
/// Window thread (late input off): a gamepad button event of controller `slot` reached the bindings.
void LogAppliedEvent(int slot, const SDL_Event& event);

/// A gamepad button or axis event through the input bindings: what WindowSDL::OnGamepadEvent does for
/// SDL_EVENT_GAMEPAD_BUTTON_DOWN/UP and SDL_EVENT_GAMEPAD_AXIS_MOTION. `slot` is the controller index.
/// The caller holds Input::InputLock().
void ApplyGamepadButton(GameControllers& controllers, int slot, int sdl_button, bool down);
void ApplyGamepadAxis(int slot, int sdl_axis, s16 value);

} // namespace Input::LateInput
