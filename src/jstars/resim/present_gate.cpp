// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// present_gate.cpp -- the command-buffer walk of a gated (re-run frame) submit, and the run totals. Standard library
// only: the packet layouts below are the ones the GPU thread decodes (video_core/amdgpu/pm4_cmds.h,
// Liverpool::ProcessGraphics), restated as plain bit fields so host tests can build this file alone.

#include "jstars/resim/present_gate.h"

#include <atomic>

namespace JStars::Resim::PresentGate {

namespace {

// PM4 type-3 opcodes (pm4_opcodes.h).
constexpr uint32_t kOpNop = 0x10;
constexpr uint32_t kOpAtomic = 0x1E;
constexpr uint32_t kOpOcclusionQuery = 0x1F;
constexpr uint32_t kOpStrmoutBufferUpdate = 0x34;
constexpr uint32_t kOpWriteData = 0x37;
constexpr uint32_t kOpMemSemaphore = 0x39;
constexpr uint32_t kOpIndirectBuffer = 0x3F;
constexpr uint32_t kOpCopyData = 0x40;
constexpr uint32_t kOpCondWrite = 0x45;
constexpr uint32_t kOpEventWrite = 0x46;
constexpr uint32_t kOpEventWriteEop = 0x47;
constexpr uint32_t kOpEventWriteEos = 0x48;
constexpr uint32_t kOpReleaseMem = 0x49;
constexpr uint32_t kOpDmaData = 0x50;

// NOP payloads of the flip marker (PM4CmdNop::PayloadType).
constexpr uint32_t kPatchedFlip = 0x68750776u;
constexpr uint32_t kPrepareFlip = 0x68750777u;
constexpr uint32_t kPrepareFlipLabel = 0x68750778u;
constexpr uint32_t kPrepareFlipInterrupt = 0x68750780u;
constexpr uint32_t kPrepareFlipInterruptLabel = 0x68750781u;

// DataSelect / InterruptSelect.
constexpr uint32_t kDataNone = 0;
constexpr uint32_t kData32 = 1;
constexpr uint32_t kData64 = 2;
constexpr uint32_t kDataGpuClock = 3;
constexpr uint32_t kDataPerfCounter = 4;
constexpr uint32_t kDataGds = 5;
constexpr uint32_t kIntIrqOnly = 1;
constexpr uint32_t kIntIrqWhenWriteConfirm = 2;
constexpr uint32_t kIntDataAfterWriteConfirm = 3;

constexpr int kMaxDepth = 8;          // nested INDIRECT_BUFFER calls
constexpr uint32_t kMaxChains = 4096; // chained INDIRECT_BUFFERs followed in one walk

class Walker {
public:
    Walker(Sink& sink, const WalkOptions& opt, WalkStats& st) : sink_(sink), opt_(opt), st_(st) {}

    bool Run(std::span<const uint32_t> cb, int depth) {
        if (depth > kMaxDepth) {
            return Bad();
        }
        size_t pos = 0;
        while (pos < cb.size()) {
            const uint32_t header = cb[pos];
            const uint32_t type = header >> 30;
            if (type == 2) { // padding
                ++pos;
                continue;
            }
            if (type != 3) {
                return Bad(); // the GPU thread stops on these too
            }
            const uint32_t count = (header >> 16) & 0x3FFF;
            const uint32_t words = (count + 1) & 0x3FFF; // body dwords (PM4Type3Header::NumWords)
            const size_t total = size_t{words} + 1;
            if (total > cb.size() - pos) {
                return Bad();
            }
            const uint32_t opcode = (header >> 8) & 0xFF;
            const std::span<const uint32_t> body = cb.subspan(pos + 1, words);
            ++st_.packets;
            if (opcode == kOpIndirectBuffer) {
                if (body.size() < 3) {
                    return Bad();
                }
                const uint64_t addr = body[0] | (uint64_t{body[1] & 0xFFFF} << 32);
                const uint32_t size = body[2] & 0xFFFFF;
                const bool chain = ((body[2] >> 20) & 1) != 0;
                if (addr == 0 || size == 0) {
                    pos += total;
                    continue;
                }
                ++st_.indirect_buffers;
                const std::span<const uint32_t> ib{reinterpret_cast<const uint32_t*>(addr), size};
                if (chain) {
                    // A chained buffer replaces the current one (the rest of this one is never read).
                    if (++chains_ > kMaxChains) {
                        return Bad();
                    }
                    cb = ib;
                    pos = 0;
                    continue;
                }
                if (!Run(ib, depth + 1)) {
                    ok_ = false;
                }
                pos += total;
                continue;
            }
            Packet(opcode, count, body);
            pos += total;
        }
        return ok_;
    }

    bool flipped() const {
        return flipped_;
    }

private:
    bool Bad() {
        ++st_.malformed;
        ok_ = false;
        return false;
    }

    void Store(uint64_t addr, uint32_t data_sel, uint64_t data, WriteKind kind) {
        switch (data_sel) {
        case kData32:
            sink_.Write(addr, data & 0xFFFFFFFFu, 4, kind);
            break;
        case kData64:
            sink_.Write(addr, data, 8, kind);
            break;
        case kDataGpuClock:
            sink_.Write(addr, sink_.GpuClock(), 8, kind);
            break;
        case kDataPerfCounter:
            sink_.Write(addr, sink_.PerfCounter(), 8, kind);
            break;
        default:
            return;
        }
        ++st_.label_writes;
    }

    void Irq() {
        sink_.SignalEop();
        ++st_.eop_irqs;
    }

    void Packet(uint32_t opcode, uint32_t count, std::span<const uint32_t> b) {
        switch (opcode) {
        case kOpEventWriteEop: {
            // event_control, address_lo, data_control (addr_hi 0-15, int_sel 24-25, data_sel 29-31), data_lo, data_hi
            if (b.size() < 5) {
                Bad();
                return;
            }
            const uint32_t data_sel = b[2] >> 29;
            const uint32_t int_sel = (b[2] >> 24) & 3;
            if (data_sel > kDataPerfCounter || int_sel == kIntDataAfterWriteConfirm ||
                (int_sel == kIntIrqOnly && data_sel != kDataNone)) {
                Bad();
                return;
            }
            const uint64_t addr = b[1] | (uint64_t{b[2] & 0xFFFF} << 32);
            Store(addr, data_sel, b[3] | (uint64_t{b[4]} << 32), WriteKind::Backing);
            if (int_sel == kIntIrqOnly || int_sel == kIntIrqWhenWriteConfirm) {
                Irq();
            }
            return;
        }
        case kOpEventWriteEos: {
            // event_control, address_lo, cmd_info (addr_hi 0-15, command 29-31), data
            if (b.size() < 4) {
                Bad();
                return;
            }
            const uint32_t command = b[2] >> 29;
            if (command == 2) { // SignalFence
                const uint64_t addr = b[1] | (uint64_t{b[2] & 0xFFFF} << 32);
                Store(addr, kData32, b[3], WriteKind::Backing);
            } else if (command == 1) { // GdsStore: needs the GPU's GDS
                ++st_.gpu_writes_skipped;
            } else {
                Bad();
            }
            return;
        }
        case kOpReleaseMem: {
            // dw1 (event), dw2 (dst_sel 16-17, int_sel 24-26, data_sel 29-31), address_lo, address_hi, data_lo, data_hi
            if (b.size() < 6) {
                Bad();
                return;
            }
            const uint32_t data_sel = b[1] >> 29;
            const uint32_t int_sel = (b[1] >> 24) & 7;
            if (data_sel > kDataGds || int_sel > kIntDataAfterWriteConfirm ||
                (int_sel == kIntIrqOnly && data_sel != kDataNone)) {
                Bad();
                return;
            }
            if (data_sel == kDataGds) {
                ++st_.gpu_writes_skipped;
            } else {
                const uint64_t addr = b[2] | (uint64_t{b[3]} << 32);
                Store(addr, data_sel, b[4] | (uint64_t{b[5]} << 32), WriteKind::Plain);
            }
            if (int_sel == kIntIrqOnly || int_sel == kIntIrqWhenWriteConfirm) {
                Irq();
            }
            return;
        }
        case kOpWriteData: {
            // control (dst_sel 8-11, wr_one_addr 16), dst_addr_lo, dst_addr_hi, data[count - 2]
            if (b.size() < 3 || count < 2) {
                Bad();
                return;
            }
            const uint32_t dst_sel = (b[0] >> 8) & 0xF;
            const bool one_addr = ((b[0] >> 16) & 1) != 0;
            if ((dst_sel != 2 && dst_sel != 5) || one_addr) {
                Bad();
                return;
            }
            const uint32_t n = count - 2;
            if (n > b.size() - 3) {
                Bad();
                return;
            }
            const uint64_t addr = b[1] | (uint64_t{b[2]} << 32);
            if (n != 0) {
                sink_.WriteBlock(addr, b.data() + 3, n);
            }
            ++st_.write_data;
            return;
        }
        case kOpMemSemaphore: {
            // dw1 (addr bits 3-31), dw2 (addr_hi 0-7, signal_type 20, sem_sel 29-31)
            if (b.size() < 2) {
                Bad();
                return;
            }
            const uint64_t addr = (b[0] & ~7u) | (uint64_t{b[1] & 0xFF} << 32);
            const uint32_t sel = b[1] >> 29;
            if (sel == 6) { // signal
                const bool write_one = ((b[1] >> 20) & 1) != 0;
                sink_.Write(addr, write_one ? 1 : sink_.Read64(addr) + 1, 8, WriteKind::Plain);
                ++st_.semaphore_signals;
            } else if (sel == 7) { // wait: never block; take the count if there is one
                const uint64_t v = sink_.Read64(addr);
                if (v > 0) {
                    sink_.Write(addr, v - 1, 8, WriteKind::Plain);
                    ++st_.semaphore_waits;
                } else {
                    ++st_.semaphore_unmet;
                }
            } else {
                Bad();
            }
            return;
        }
        case kOpNop: {
            if (count == 0 || b.empty()) {
                return;
            }
            const uint32_t payload = b[0];
            if (payload == kPatchedFlip) {
                // Only a buffer patched by a normal (non-gated) submit carries this; the flip it stands for was
                // requested then. Nothing to do here.
                return;
            }
            const bool marker = payload == kPrepareFlip || payload == kPrepareFlipLabel ||
                                payload == kPrepareFlipInterrupt || payload == kPrepareFlipInterruptLabel;
            if (!marker || !opt_.flip || flipped_) {
                return;
            }
            // What PatchFlipRequest turns the marker into: lock-label write + flip, then the marker's own label write
            // (WRITE_DATA) or end-of-pipe label + interrupt. The lock label and the flip are the Sink's Flip.
            flipped_ = true;
            ++st_.flips;
            sink_.Flip();
            if (payload == kPrepareFlipLabel || payload == kPrepareFlipInterruptLabel) {
                if (b.size() < 4) {
                    Bad();
                    return;
                }
                if (payload == kPrepareFlipLabel) {
                    const uint64_t addr = (b[1] & ~3u) | (uint64_t{b[2]} << 32);
                    Store(addr, kData32, b[3], WriteKind::Plain);
                } else {
                    const uint64_t addr = (b[1] & ~3u) | (uint64_t{b[2] & 0xFFFF} << 32);
                    Store(addr, kData32, b[3], WriteKind::Backing);
                    Irq();
                }
            } else if (payload == kPrepareFlipInterrupt) {
                Irq();
            }
            return;
        }
        case kOpEventWrite: {
            // Occlusion / pipeline-stat dumps (event_index 1-3) write query results: GPU work.
            if (!b.empty()) {
                const uint32_t index = (b[0] >> 8) & 0xF;
                if (index >= 1 && index <= 3) {
                    ++st_.gpu_writes_skipped;
                }
            }
            return;
        }
        case kOpDmaData:
        case kOpCopyData:
        case kOpStrmoutBufferUpdate:
        case kOpAtomic:
        case kOpOcclusionQuery:
        case kOpCondWrite:
            ++st_.gpu_writes_skipped;
            return;
        default:
            return; // state, draws, dispatches, waits: GPU work only
        }
    }

    Sink& sink_;
    const WalkOptions& opt_;
    WalkStats& st_;
    uint32_t chains_ = 0;
    bool flipped_ = false;
    bool ok_ = true;
};

void Add(WalkStats& a, const WalkStats& b) {
    a.packets += b.packets;
    a.label_writes += b.label_writes;
    a.eop_irqs += b.eop_irqs;
    a.write_data += b.write_data;
    a.semaphore_signals += b.semaphore_signals;
    a.semaphore_waits += b.semaphore_waits;
    a.semaphore_unmet += b.semaphore_unmet;
    a.indirect_buffers += b.indirect_buffers;
    a.flips += b.flips;
    a.flip_marker_missing += b.flip_marker_missing;
    a.gpu_writes_skipped += b.gpu_writes_skipped;
    a.malformed += b.malformed;
}

std::atomic<IdleWaiter> g_idle_waiter{nullptr};

struct AtomicTotals {
    std::atomic<uint64_t> submits{0};
    std::atomic<uint64_t> submit_dones{0};
    std::atomic<uint64_t> flips{0};
    std::atomic<uint64_t> vblanks{0};
    std::atomic<uint64_t> vblank_waits{0};
    std::atomic<uint64_t> idle_waits{0};
    std::atomic<uint64_t> idle_timeouts{0};
};
AtomicTotals g_totals;
std::atomic_flag g_walk_lock = ATOMIC_FLAG_INIT;
WalkStats g_walk; // under g_walk_lock

class SpinGuard {
public:
    SpinGuard() {
        while (g_walk_lock.test_and_set(std::memory_order_acquire)) {
        }
    }
    ~SpinGuard() {
        g_walk_lock.clear(std::memory_order_release);
    }
    SpinGuard(const SpinGuard&) = delete;
    SpinGuard& operator=(const SpinGuard&) = delete;
};

} // namespace

bool Walk(std::span<const uint32_t> dcb, Sink& sink, const WalkOptions& opt, WalkStats& stats) {
    Walker w(sink, opt, stats);
    return w.Run(dcb, 0);
}

WalkStats WalkSubmit(uint32_t count, const uint32_t* const* dcb_addrs, const uint32_t* dcb_sizes_bytes, bool flip,
                     Sink& sink) {
    WalkStats st;
    for (uint32_t i = 0; i < count; ++i) {
        if (dcb_addrs == nullptr || dcb_sizes_bytes == nullptr || dcb_addrs[i] == nullptr) {
            ++st.malformed;
            continue;
        }
        WalkOptions opt;
        opt.flip = flip && i + 1 == count;
        Walk(std::span<const uint32_t>{dcb_addrs[i], dcb_sizes_bytes[i] / 4u}, sink, opt, st);
    }
    if (flip && st.flips == 0) {
        ++st.flips;
        ++st.flip_marker_missing;
        sink.Flip();
    }
    return st;
}

void SetGpuIdleWaiter(IdleWaiter waiter) {
    g_idle_waiter.store(waiter, std::memory_order_release);
}

bool WaitGpuIdle(uint32_t timeout_ms) {
    g_totals.idle_waits.fetch_add(1, std::memory_order_relaxed);
    const IdleWaiter w = g_idle_waiter.load(std::memory_order_acquire);
    if (w == nullptr || w(timeout_ms)) {
        return true;
    }
    g_totals.idle_timeouts.fetch_add(1, std::memory_order_relaxed);
    return false;
}

void Count(Event e, uint64_t vblanks) {
    switch (e) {
    case Event::SubmitDone:
        g_totals.submit_dones.fetch_add(1, std::memory_order_relaxed);
        break;
    case Event::Flip:
        g_totals.flips.fetch_add(1, std::memory_order_relaxed);
        g_totals.vblanks.fetch_add(vblanks, std::memory_order_relaxed);
        break;
    case Event::VblankWait:
        g_totals.vblank_waits.fetch_add(1, std::memory_order_relaxed);
        break;
    }
}

void CountSubmit(const WalkStats& s) {
    g_totals.submits.fetch_add(1, std::memory_order_relaxed);
    SpinGuard g;
    Add(g_walk, s);
}

Totals GetTotals() {
    Totals t;
    t.submits = g_totals.submits.load(std::memory_order_relaxed);
    t.submit_dones = g_totals.submit_dones.load(std::memory_order_relaxed);
    t.flips = g_totals.flips.load(std::memory_order_relaxed);
    t.vblanks = g_totals.vblanks.load(std::memory_order_relaxed);
    t.vblank_waits = g_totals.vblank_waits.load(std::memory_order_relaxed);
    t.idle_waits = g_totals.idle_waits.load(std::memory_order_relaxed);
    t.idle_timeouts = g_totals.idle_timeouts.load(std::memory_order_relaxed);
    SpinGuard g;
    t.walk = g_walk;
    return t;
}

void ResetTotals() {
    g_totals.submits.store(0, std::memory_order_relaxed);
    g_totals.submit_dones.store(0, std::memory_order_relaxed);
    g_totals.flips.store(0, std::memory_order_relaxed);
    g_totals.vblanks.store(0, std::memory_order_relaxed);
    g_totals.vblank_waits.store(0, std::memory_order_relaxed);
    g_totals.idle_waits.store(0, std::memory_order_relaxed);
    g_totals.idle_timeouts.store(0, std::memory_order_relaxed);
    SpinGuard g;
    g_walk = WalkStats{};
}

} // namespace JStars::Resim::PresentGate
