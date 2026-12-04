// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// lowlat.h -- presentation-only latency switches (research\LATENCY_BREAKDOWN.md). Pure logic (standard library only) so
// host tests can drive it; the emulator glue is in core/libraries/videoout/driver.cpp and renderer_vulkan/vk_swapchain.cpp.
// All off by default (R-QA-02). None of them changes what the game sees or when it sees it (R-GFX-01): the emulated
// vblank / flip slots, flip status, flip and vblank events and display buffer labels keep their stock timing.
//
//   JSTARS_LOWLAT_EARLY=1      Present a flipped frame on the host as soon as its GPU work is done, instead of at the
//                              next emulated flip slot (stock: the frame waits ~26-33 ms in the flip queue). The guest
//                              still gets the flip completion at the slot. Only for a frame that is next in line (no
//                              other flip queued before it); otherwise the stock path presents it at its slot.
//   JSTARS_LOWLAT_PACE_MARGIN=<ms>|off   (default 2)
//   JSTARS_LOWLAT_PACE_LEAD=<ms>|off     (default 20)
//   JSTARS_LOWLAT_PACE=0                 (both off: the unpaced early present of 4780892)
//                              Pacing of early presents (research\LATENCY_BREAKDOWN.md section 9). An early frame is
//                              held until the later of: the previous host present + one flip period - MARGIN (no short
//                              frame after a late one), and this frame's flip slot - LEAD (a fixed LEAD ms ahead of the
//                              slot grid, so a few ms of submit jitter no longer reach the screen). It is never held
//                              past its own flip slot, so it is never later than stock. Host side only.
//   JSTARS_LOWLAT_PRESENT=mailbox|immediate|fifo|fifo_relaxed
//                              Swapchain present mode, overriding the config's present_mode (falls back to FIFO when
//                              the surface lacks it, like the stock code).
//   JSTARS_LOWLAT_IMAGES=min|<n>
//                              Swapchain image count: "min" = the surface's minimum (stock: minimum + 1). The pool of
//                              presenter frames keeps its stock size, so the GPU thread never waits more for a frame.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <deque>
#include <string>
#include <vector>

namespace JStars::LowLat {

enum class PresentMode : std::uint8_t {
    Config, // no override
    Mailbox,
    Immediate,
    Fifo,
    FifoRelaxed,
};

struct Config {
    bool early = false;
    PresentMode present_mode = PresentMode::Config;
    bool images_min = false;
    std::uint32_t images = 0; // explicit count (0 = none)
    double pace_margin_ms = 2.0; // < 0: off
    double pace_lead_ms = 20.0;  // < 0: off
};

/// Earliest host present time (ms, any one steady clock) for an early frame whose GPU work was done at `ready`.
/// `last_present`: the previous host present (< 0: none). `last_slot`: the most recent emulated flip slot before this
/// frame's own slot (< 0: unknown), so this frame's slot is expected at last_slot + period. `period`: the flip period
/// (flip_rate + 1 vblanks). The caller also stops holding when the frame's real slot arrives (never later than stock).
double PacedPresentTime(const Config& c, double ready, double last_present, double last_slot, double period);

/// Reads the switches through `env` (name -> value, "" when unset).
Config Parse(const std::function<std::string(const char*)>& env);

/// The process-wide switches (std::getenv, read once). Logged once by the caller that first needs them.
const Config& Get();
/// One line for the log ("early=1 present=config images=stock pace=2/20").
std::string Describe(const Config& c);
const char* PresentModeName(PresentMode m);

/// Should a flip that the GPU thread just turned into a presenter frame be presented on the host now (true) or at its
/// emulated flip slot (false, stock)? `index` -1 is a blank flip; `queued` is how many flip requests wait before it;
/// `resim` is a re-run frame (those never present at all).
bool PresentEarly(const Config& c, std::int32_t index, std::size_t queued, bool resim);

/// Swapchain image count. `min_count` / `max_count` are the surface capabilities (max 0 = no limit). Stock is
/// min_count + 1 (clamped to max_count).
std::uint32_t SwapchainImages(const Config& c, std::uint32_t min_count, std::uint32_t max_count);
/// The presenter frame pool size for a swapchain that got `actual` images: never below the stock count, so a smaller
/// swapchain does not make the GPU thread wait for a free frame more often than stock does.
std::uint32_t FramePool(std::uint32_t actual, std::uint32_t min_count, std::uint32_t max_count);

// ------------------------------------------------------------------------------------------------ per-frame stages

/// One game frame's way to the screen (milliseconds on one steady clock; -1 = not seen). Telemetry (perf.csv) writes
/// one row per frame from these.
struct FrameStage {
    std::uint64_t seq = 0;       // flip number (driver order, re-run frames excluded)
    double submit = -1;          // the game's flip reached video out (sceVideoOutSubmitFlip / the EOP flip)
    double gpu_done = -1;        // the frame's GPU work (game rendering + the presenter's copy) finished
    double present = -1;         // host vkQueuePresent returned for this frame
    double present_cpu = -1;     // how long the host Present call took
    double slot = -1;            // the guest saw the flip complete (emulated flip slot)
    std::uint64_t vblank = 0;    // emulated vblank counter at the host present
    bool early = false;          // presented before its flip slot (JSTARS_LOWLAT_EARLY)
    double hold = -1;            // how long pacing held the frame after its GPU work was done (early frames)
    bool presented = false;
    bool slotted = false;
    // filled by the caller at the present
    std::uint32_t missed = 0;
    std::uint32_t compiles = 0;
    std::uint32_t pad_reads = 0;
    double pad_to_present = -1;
};

/// Collects the stages of frames in flight and hands them out in flip order once both the host present and the guest
/// flip slot happened (either order). Not thread safe (the caller locks).
class StageLog {
public:
    static constexpr std::size_t kMaxPending = 64; // a frame that never completes is written incomplete after this

    void Submit(std::uint64_t seq, double t);
    void GpuDone(std::uint64_t seq, double t);
    /// The host present; returns the record so the caller can fill its per-present counters.
    FrameStage& Present(std::uint64_t seq, double t, double cpu_ms, std::uint64_t vblank, bool early,
                        double hold_ms = -1);
    void Slot(std::uint64_t seq, double t);
    /// Frames ready to write, oldest first.
    std::vector<FrameStage> TakeReady();
    /// Everything left (shutdown).
    std::vector<FrameStage> TakeAll();
    std::size_t Pending() const {
        return pending_.size();
    }

private:
    FrameStage& At(std::uint64_t seq);
    std::deque<FrameStage> pending_; // ascending seq
};

} // namespace JStars::LowLat
