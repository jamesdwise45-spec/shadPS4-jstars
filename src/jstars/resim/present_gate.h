// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// present_gate.h -- what a re-simulated frame may still do on the GPU and video-out side (SNAPSHOT_DESIGN section 9.2).
//
// While JStars::Resim::InResim() is true (the resim driver re-runs an already played frame; only ever true with
// JSTARS_NETPLAY_WINDOW > 0), the game must simulate only:
//   - GPU submits do no GPU work. Their command buffers are walked for the completion side effects the game waits on
//     (EVENT_WRITE_EOP / EVENT_WRITE_EOS / RELEASE_MEM label writes and their interrupts, WRITE_DATA to memory,
//     MEM_SEMAPHORE signals, the flip marker's label / interrupt) and only those are performed, in command order.
//   - A flip completes at once without presenting; the flip and vblank counters advance by one game frame.
//   - Vblank waits return at once.
// With InResim() false every hook takes the stock path unchanged.
//
// The command-buffer walk is pure logic (standard library only) over a Sink, so host tests can run it on synthetic
// command buffers; the emulator's Sink lives next to the submit functions in gnmdriver.cpp.
#pragma once

#include <cstdint>
#include <span>

namespace JStars::Resim {

/// Defined in resim_driver.cpp: true while the guest runs a re-simulated frame.
bool InResim();
/// Defined in resim_driver.cpp: true while the running frame must not be presented (re-runs; run-ahead's real
/// frames and its speculative frames that were already shown).
bool PresentHeld();

namespace PresentGate {

/// True while a frame that must not be presented executes: GPU submits, flips and vblank waits take the gated path.
inline bool Active() {
    return PresentHeld();
}

// ------------------------------------------------------------------------------------------------ command-buffer walk

/// How a label write reaches guest memory (mirrors the GPU thread: EOP / EOS fences go through the memory manager's
/// backing so a GPU-watched page does not fault; WRITE_DATA, RELEASE_MEM and semaphores are plain stores).
enum class WriteKind : uint8_t {
    Backing,
    Plain,
};

/// Receives the side effects of a gated submit, in command order.
class Sink {
public:
    virtual ~Sink() = default;
    /// Store `bytes` (4 or 8) of `value` at guest address `addr`.
    virtual void Write(uint64_t addr, uint64_t value, uint32_t bytes, WriteKind kind) = 0;
    /// WRITE_DATA: store `dwords` dwords at `addr`.
    virtual void WriteBlock(uint64_t addr, const uint32_t* data, uint32_t dwords) = 0;
    /// MEM_SEMAPHORE: the 64-bit semaphore at `addr`.
    virtual uint64_t Read64(uint64_t addr) = 0;
    /// The graphics end-of-pipe interrupt (equeue GraphicsCore events of type GfxEop).
    virtual void SignalEop() = 0;
    /// The flip of a submit-and-flip, at the position of its flip marker (before the marker's own label/interrupt).
    virtual void Flip() = 0;
    /// Values for DATA_SEL GpuClock64 / PerfCounter.
    virtual uint64_t GpuClock() = 0;
    virtual uint64_t PerfCounter() = 0;
};

/// What one walk did. Fields are added up across a submit (and across the run, see Totals).
struct WalkStats {
    uint64_t packets = 0;             // type-3 packets visited (all buffers, incl. indirect)
    uint64_t label_writes = 0;        // EOP / EOS / RELEASE_MEM / flip-marker label stores
    uint64_t eop_irqs = 0;            // GfxEop interrupts signalled
    uint64_t write_data = 0;          // WRITE_DATA packets performed
    uint64_t semaphore_signals = 0;   // MEM_SEMAPHORE signals performed
    uint64_t semaphore_waits = 0;     // MEM_SEMAPHORE waits taken (counter > 0: decremented)
    uint64_t semaphore_unmet = 0;     // MEM_SEMAPHORE waits on a zero counter (skipped, not blocked on)
    uint64_t indirect_buffers = 0;    // INDIRECT_BUFFER calls / chains followed
    uint64_t flips = 0;               // flip markers acted on (Sink::Flip calls)
    uint64_t flip_marker_missing = 0; // flip submit without a flip marker (Flip called at the end instead)
    uint64_t gpu_writes_skipped = 0;  // packets whose memory writes need real GPU work (DMA, queries, GDS): skipped
    uint64_t malformed = 0;           // unknown packet type, packet past the end, bad field, nesting too deep
};

struct WalkOptions {
    /// The buffer is the last DCB of a submit-and-flip: its first flip marker (PrepareFlip* NOP) is the flip.
    bool flip = false;
};

/// Walks one DCB and performs its completion side effects on `sink`. Draws, dispatches, register writes, DMA and
/// waits are skipped (a wait never blocks). Returns true if the buffer parsed to the end without a malformed packet.
bool Walk(std::span<const uint32_t> dcb, Sink& sink, const WalkOptions& opt, WalkStats& stats);

/// Walks the DCBs of one submit (sizes in bytes, as the guest passes them). With `flip`, the last DCB carries the flip
/// marker; if none is found, Sink::Flip runs after the last buffer (counted in flip_marker_missing). CCBs carry no
/// completion signals and are not walked.
WalkStats WalkSubmit(uint32_t count, const uint32_t* const* dcb_addrs, const uint32_t* dcb_sizes_bytes, bool flip,
                     Sink& sink);

// ------------------------------------------------------------------------------------------------ video-out pacing

/// Vblanks one flip stands for: flip_rate 0 = every vblank (60 Hz), 1 = every second vblank (30 fps), ...
constexpr uint64_t VblanksPerFlip(int flip_rate) {
    return flip_rate < 0 ? 1u : static_cast<uint64_t>(flip_rate) + 1u;
}

// ------------------------------------------------------------------------------------------------ GPU idle before Load

/// Waits up to `timeout_ms` until no command buffer is queued or running. Returns false on timeout.
using IdleWaiter = bool (*)(uint32_t timeout_ms);

/// Installed by the GNM driver at library registration (no behaviour change by itself).
void SetGpuIdleWaiter(IdleWaiter waiter);

/// For the resim driver before a Load: true once the GPU is idle (no command buffer of a frame being undone still
/// reads or writes guest memory), false on timeout. True at once when no waiter is installed (host tests).
bool WaitGpuIdle(uint32_t timeout_ms = 2000);

// ------------------------------------------------------------------------------------------------ run totals

struct Totals {
    uint64_t submits = 0;           // gated GPU submits
    uint64_t submit_dones = 0;      // gated sceGnmSubmitDone calls
    uint64_t flips = 0;             // flips completed at once (video-out side)
    uint64_t vblanks = 0;           // virtual vblanks added by those flips
    uint64_t vblank_waits = 0;      // sceVideoOutWaitVblank calls returned at once
    uint64_t idle_waits = 0;        // WaitGpuIdle calls
    uint64_t idle_timeouts = 0;     // ... that timed out
    WalkStats walk;                 // summed walk stats of the gated submits
};

enum class Event : uint8_t {
    SubmitDone,
    Flip,
    VblankWait,
};

/// Counts a gated event (`n` virtual vblanks for Flip).
void Count(Event e, uint64_t vblanks = 0);
/// Adds a gated submit's walk.
void CountSubmit(const WalkStats& s);
Totals GetTotals();
void ResetTotals();

} // namespace PresentGate
} // namespace JStars::Resim
