// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// sdl_pump_cadence_bench.cpp -- host measurement of how old the pad state is when the game reads it, with the same SDL
// (externals/sdl3, static) and the same main loop shape as shadPS4 (SDL_WaitEvent on the main thread, a visible
// window, an open joystick, 4 SDL timers at 4 ms like WindowSDL::InitTimers). No emulator, no game.
//
// A virtual joystick stands in for the pad. A "device" thread changes its button at random times (the moment the
// OS would have the new HID report). A "guest" thread reads at 30 Hz like the game's scePadReadState:
//   event mode: the read sees what the main thread last applied from SDL events (shadPS4 today);
//   late mode:  the read calls SDL_UpdateJoysticks() itself and queries the button (JSTARS_LATE_INPUT).
// Reported per phase:
//   pump interval      main-thread SDL_UpdateJoysticks cadence (from the virtual joystick's Update callback)
//   read staleness     time since the state the read returns was last refreshed from the device
//   visible lag        device change -> state the game can read (event mode: event applied on the main thread)
//   frame slips        changes made before a read that the read did not see (they reach the game a frame late)
//   cpu                process CPU % of one core over the phase (timers on vs off shows the SDLTimer cost)
//
//   build (VS x64 prompt): clang-cl /std:c++20 /O2 /EHsc /MD /I <sdl3>\include sdl_pump_cadence_bench.cpp
//       <Build>\externals\sdl3\SDL3-static.lib setupapi.lib winmm.lib imm32.lib version.lib ole32.lib oleaut32.lib
//       cfgmgr32.lib user32.lib gdi32.lib shell32.lib advapi32.lib hid.lib
//   run:   sdl_pump_cadence_bench.exe [seconds_per_phase=10]

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

#include <SDL3/SDL.h>
#define NOMINMAX
#include <windows.h>

namespace {

using Clock = std::chrono::steady_clock;
double NowUs() {
    return std::chrono::duration<double, std::micro>(Clock::now().time_since_epoch()).count();
}

std::atomic<DWORD> g_main_tid{0};
std::atomic<double> g_last_main_pump_us{0};
std::mutex g_pump_mutex;
std::vector<double> g_pump_times; // main-thread pumps only

// Event-mode "game state" (what WindowSDL::OnGamepadEvent writes into GameController::m_state).
std::atomic<int> g_event_button{0};
std::atomic<double> g_event_applied_us{0};
std::atomic<double> g_event_refresh_us{0}; // last main-thread pump time when the state was current

// Device side: button value and the time it was set.
std::atomic<int> g_device_button{0};
std::atomic<double> g_device_set_us{0};
std::mutex g_lag_mutex;
std::vector<double> g_visible_lag; // device set -> applied (event mode)

SDL_Joystick* g_joy = nullptr;
SDL_JoystickID g_joy_id = 0;

void SDLCALL VirtualUpdate(void* /*userdata*/) {
    if (GetCurrentThreadId() == g_main_tid.load()) {
        const double t = NowUs();
        g_last_main_pump_us.store(t);
        std::lock_guard lk(g_pump_mutex);
        g_pump_times.push_back(t);
    }
}

// Same work as GameController::PollState: lock, copy a state into a 64-entry ring.
struct FakeState {
    unsigned char bytes[320];
};
struct FakeController {
    std::mutex m;
    FakeState state{};
    FakeState ring[64]{};
    int head = 0;
};
FakeController g_ctrl[4];
Uint32 SDLCALL PollController(void* userdata, SDL_TimerID, Uint32 interval) {
    auto* c = static_cast<FakeController*>(userdata);
    std::lock_guard lk(c->m);
    c->state.bytes[0]++;
    c->ring[c->head] = c->state;
    c->head = (c->head + 1) & 63;
    return interval;
}

double ProcessCpuUs() {
    FILETIME c, e, k, u;
    GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
    auto conv = [](FILETIME f) {
        return (double)(((unsigned long long)f.dwHighDateTime << 32) | f.dwLowDateTime) / 10.0;
    };
    return conv(k) + conv(u);
}

struct Pct {
    double p50, p99, max, mean;
};
Pct Stats(std::vector<double> v) {
    if (v.empty()) {
        return {0, 0, 0, 0};
    }
    std::sort(v.begin(), v.end());
    double sum = 0;
    for (double x : v) {
        sum += x;
    }
    auto at = [&](double q) { return v[std::min(v.size() - 1, (size_t)(q * (v.size() - 1) + 0.5))]; };
    return {at(0.5), at(0.99), v.back(), sum / v.size()};
}

struct PhaseResult {
    const char* name;
    Pct pump, stale, lag;
    int changes = 0, slips = 0, reads = 0;
    double cpu_pct = 0;
    Pct late_call;
};

std::atomic<bool> g_phase_running{false};
std::atomic<bool> g_late{false};

void DeviceThread(std::atomic<bool>* quit) {
    std::mt19937 rng(1234);
    std::uniform_real_distribution<double> gap(40000.0, 120000.0); // 40-120 ms between changes
    while (!quit->load()) {
        std::this_thread::sleep_for(std::chrono::microseconds((long long)gap(rng)));
        if (!g_phase_running.load()) {
            continue;
        }
        const int v = g_device_button.load() ^ 1;
        g_device_set_us.store(NowUs());
        g_device_button.store(v);
        SDL_SetJoystickVirtualButton(g_joy, 0, v != 0);
    }
}

PhaseResult RunPhase(const char* name, double seconds, bool late, bool timers, bool minimized, SDL_Window* win) {
    PhaseResult r{};
    r.name = name;
    if (minimized) {
        SDL_MinimizeWindow(win);
    } else {
        SDL_RestoreWindow(win);
    }
    SDL_TimerID ids[4]{};
    if (timers) {
        for (int i = 0; i < 4; ++i) {
            ids[i] = SDL_AddTimer(4, PollController, &g_ctrl[i]);
        }
    }
    // Settle.
    const double settle_end = NowUs() + 500000;
    while (NowUs() < settle_end) {
        SDL_Event e;
        SDL_WaitEventTimeout(&e, 10);
    }
    {
        std::lock_guard lk(g_pump_mutex);
        g_pump_times.clear();
    }
    {
        std::lock_guard lk(g_lag_mutex);
        g_visible_lag.clear();
    }
    g_late.store(late);
    // Late mode: gamepad events are not applied on the main thread (the sampler owns the state).
    SDL_SetEventEnabled(SDL_EVENT_JOYSTICK_BUTTON_DOWN, !late);
    SDL_SetEventEnabled(SDL_EVENT_JOYSTICK_BUTTON_UP, !late);

    std::atomic<bool> guest_quit{false};
    std::vector<double> stale, late_call;
    int changes = 0, slips = 0, reads = 0;
    std::thread guest([&] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        HANDLE t = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        double next = NowUs() + 33333.3;
        int last_seen = -1;
        double last_seen_device_set = 0;
        while (!guest_quit.load()) {
            const double wait = next - NowUs();
            if (wait > 0) {
                LARGE_INTEGER due;
                due.QuadPart = -(LONGLONG)(wait * 10.0);
                SetWaitableTimerEx(t, &due, 0, nullptr, nullptr, nullptr, 0);
                WaitForSingleObject(t, INFINITE);
            }
            next += 33333.3;
            // The read.
            const double device_set = g_device_set_us.load();
            const int device_val = g_device_button.load();
            const double r0 = NowUs();
            int seen;
            if (g_late.load()) {
                SDL_UpdateJoysticks();
                seen = SDL_GetJoystickButton(g_joy, 0) ? 1 : 0;
                const double r1 = NowUs();
                late_call.push_back(r1 - r0);
                stale.push_back(r1 - r0); // the state is as of the update inside this call
            } else {
                seen = g_event_button.load();
                stale.push_back(r0 - g_last_main_pump_us.load());
            }
            ++reads;
            // A change the device made before this read started: did the read see it?
            if (device_set != last_seen_device_set && device_set < r0) {
                ++changes;
                if (seen != device_val) {
                    ++slips;
                }
                last_seen_device_set = device_set;
            }
            last_seen = seen;
        }
        (void)last_seen;
        CloseHandle(t);
    });

    g_phase_running.store(true);
    const double cpu0 = ProcessCpuUs();
    const double w0 = NowUs();
    const double end = w0 + seconds * 1e6;
    while (NowUs() < end) {
        SDL_Event e;
        // shadPS4's loop is SDL_WaitEvent (infinite); a timeout here only lets the phase end.
        if (!SDL_WaitEventTimeout(&e, 50)) {
            continue;
        }
        if (e.type == SDL_EVENT_JOYSTICK_BUTTON_DOWN || e.type == SDL_EVENT_JOYSTICK_BUTTON_UP) {
            const double t = NowUs();
            g_event_button.store(e.jbutton.down ? 1 : 0);
            g_event_applied_us.store(t);
            std::lock_guard lk(g_lag_mutex);
            g_visible_lag.push_back(t - g_device_set_us.load());
        }
    }
    const double cpu1 = ProcessCpuUs();
    const double w1 = NowUs();
    g_phase_running.store(false);
    guest_quit.store(true);
    guest.join();
    for (auto id : ids) {
        if (id) {
            SDL_RemoveTimer(id);
        }
    }
    std::vector<double> intervals;
    {
        std::lock_guard lk(g_pump_mutex);
        for (size_t i = 1; i < g_pump_times.size(); ++i) {
            intervals.push_back(g_pump_times[i] - g_pump_times[i - 1]);
        }
    }
    r.pump = Stats(intervals);
    r.stale = Stats(stale);
    {
        std::lock_guard lk(g_lag_mutex);
        r.lag = Stats(g_visible_lag);
    }
    r.late_call = Stats(late_call);
    r.changes = changes;
    r.slips = slips;
    r.reads = reads;
    r.cpu_pct = 100.0 * (cpu1 - cpu0) / (w1 - w0);
    // Resync event state for the next phase.
    g_event_button.store(g_device_button.load());
    return r;
}

} // namespace

int main(int argc, char** argv) {
    const double secs = argc > 1 ? std::atof(argv[1]) : 10.0;
    g_main_tid.store(GetCurrentThreadId());
    // Like EmulatorSettings.IsBackgroundControllerInput(): keep pad input while the window is minimized/unfocused,
    // so the minimized phases measure the pump cadence instead of SDL's focus filter.
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        std::printf("SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }
    SDL_Window* win = SDL_CreateWindow("pump cadence bench", 320, 180, 0);
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.naxes = 6;
    desc.nbuttons = 15;
    desc.Update = VirtualUpdate;
    g_joy_id = SDL_AttachVirtualJoystick(&desc);
    g_joy = SDL_OpenJoystick(g_joy_id);
    if (!win || !g_joy) {
        std::printf("setup failed: %s\n", SDL_GetError());
        return 1;
    }
    std::atomic<bool> quit{false};
    std::thread dev(DeviceThread, &quit);

    std::vector<PhaseResult> res;
    res.push_back(RunPhase("today: events + 4x4ms timers, visible", secs, false, true, false, win));
    res.push_back(RunPhase("events, no timers, visible", secs, false, false, false, win));
    res.push_back(RunPhase("late read, no timers, visible", secs, true, false, false, win));
    res.push_back(RunPhase("today: events + timers, minimized", secs, false, true, true, win));
    res.push_back(RunPhase("late read, no timers, minimized", secs, true, false, true, win));
    quit.store(true);
    dev.join();

    std::printf("phase | pump p50/p99/max ms | read staleness p50/p99/max ms | visible lag p50/p99/max ms | "
                "slips/changes | late call p50/max us | cpu %% core\n");
    for (auto& r : res) {
        std::printf("%s | %.2f/%.2f/%.2f | %.2f/%.2f/%.2f | %.2f/%.2f/%.2f | %d/%d | %.1f/%.1f | %.1f\n", r.name,
                    r.pump.p50 / 1000, r.pump.p99 / 1000, r.pump.max / 1000, r.stale.p50 / 1000, r.stale.p99 / 1000,
                    r.stale.max / 1000, r.lag.p50 / 1000, r.lag.p99 / 1000, r.lag.max / 1000, r.slips, r.changes,
                    r.late_call.p50, r.late_call.max, r.cpu_pct);
    }
    SDL_CloseJoystick(g_joy);
    SDL_DetachVirtualJoystick(g_joy_id);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
}
