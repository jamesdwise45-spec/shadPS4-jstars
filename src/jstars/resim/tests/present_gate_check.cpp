// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// present_gate_check.cpp -- host test of the re-run frame submit walk (jstars/resim/present_gate.*). Synthetic command
// buffers in host memory; a recording Sink performs the writes and logs every side effect in order.
//
// Asserted: every completion side effect the GPU thread would perform happens once, with the right address, size,
// value and write path (EOP / EOS through the backing, WRITE_DATA / RELEASE_MEM / semaphores plain), interrupts only
// where int_sel asks for one; draws, register writes, DMA and queries do nothing; a wait (WAIT_REG_MEM on a label that
// never matches, a semaphore at zero) never blocks; indirect buffers are called, chains replace the rest of the
// buffer; the flip happens at the flip marker of the last DCB of a submit-and-flip, before the marker's own label /
// interrupt, once, and never for a plain submit; a missing marker still flips (at the end); malformed buffers stop
// without touching memory past the end; vblanks per flip follow the flip rate; the idle waiter is called and its
// timeout counted; run totals add up.
//
// Built two ways by tools\netplay\Test-PresentGate.ps1: standalone (raw packet words as the GNM driver writes them),
// and with PRESENT_GATE_FORK_LAYOUT, where the same packets are also built with the fork's own PM4 structs
// (video_core/amdgpu/pm4_cmds.h) to prove the walk decodes the fields where the GPU thread reads them.
// This file is not named *_test.cpp on purpose: Test-Resim.ps1 links its tests without present_gate.cpp.

#include <cstdint>
#include <cstdio>
#include <chrono>
#include <cstring>
#include <span>
#include <string>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "jstars/netcore/tests/check.h"
#include "jstars/resim/present_gate.h"

#ifdef PRESENT_GATE_FORK_LAYOUT
#include "video_core/amdgpu/pm4_cmds.h"
#endif

using namespace JStars::Resim;
namespace PG = JStars::Resim::PresentGate;

// The walk and the totals do not read InResim() / PresentHeld(); Active() reads PresentHeld(). The emulator links the driver's definition.
namespace {
bool g_in_resim = false;
}
bool JStars::Resim::InResim() {
    return g_in_resim;
}
bool JStars::Resim::PresentHeld() {
    return g_in_resim; // the driver sets both together for a re-run
}

namespace {

// ------------------------------------------------------------------------------------------------ recording sink

struct Ev {
    char kind; // W write, B block, E eop irq, F flip
    uint64_t addr;
    uint64_t value;
    uint32_t bytes;
    PG::WriteKind wk;
};

class RecSink final : public PG::Sink {
public:
    std::vector<Ev> ev;
    uint64_t clock = 0x1111222233334444ull;
    uint64_t perf = 0x5555666677778888ull;

    void Write(uint64_t addr, uint64_t value, uint32_t bytes, PG::WriteKind kind) override {
        std::memcpy(reinterpret_cast<void*>(addr), &value, bytes);
        ev.push_back({'W', addr, value, bytes, kind});
    }
    void WriteBlock(uint64_t addr, const uint32_t* data, uint32_t dwords) override {
        std::memcpy(reinterpret_cast<void*>(addr), data, dwords * 4u);
        ev.push_back({'B', addr, dwords, dwords * 4u, PG::WriteKind::Plain});
    }
    uint64_t Read64(uint64_t addr) override {
        uint64_t v;
        std::memcpy(&v, reinterpret_cast<const void*>(addr), 8);
        return v;
    }
    void SignalEop() override {
        ev.push_back({'E', 0, 0, 0, PG::WriteKind::Plain});
    }
    void Flip() override {
        ev.push_back({'F', 0, 0, 0, PG::WriteKind::Plain});
    }
    uint64_t GpuClock() override {
        return clock;
    }
    uint64_t PerfCounter() override {
        return perf;
    }
    int Count(char k) const {
        int n = 0;
        for (const auto& e : ev) {
            n += e.kind == k;
        }
        return n;
    }
    std::string Kinds() const {
        std::string s;
        for (const auto& e : ev) {
            s += e.kind;
        }
        return s;
    }
};

// ------------------------------------------------------------------------------------------------ packet builders

uint32_t Lo(const void* p) {
    return static_cast<uint32_t>(reinterpret_cast<uint64_t>(p));
}
uint32_t Hi(const void* p) {
    return static_cast<uint32_t>(reinterpret_cast<uint64_t>(p) >> 32);
}

struct Cb {
    std::vector<uint32_t> w;

    // Type-3 header: count = body dwords - 1.
    void Hdr(uint32_t opcode, uint32_t body) {
        w.push_back((3u << 30) | (((body - 1) & 0x3FFF) << 16) | (opcode << 8));
    }
    void Pad() {
        w.push_back(0x80000000u); // type 2
    }
    void Draw() { // SET_CONTEXT_REG + DRAW_INDEX_AUTO
        Hdr(0x69, 2);
        w.push_back(0x200);
        w.push_back(0xDEAD);
        Hdr(0x2D, 2);
        w.push_back(3);
        w.push_back(2);
    }
    void WaitRegMem(const void* addr, uint32_t ref) { // never satisfied in the tests
        Hdr(0x3C, 6);
        w.push_back(0x13); // function "equal", mem space
        w.push_back(Lo(addr));
        w.push_back(Hi(addr));
        w.push_back(ref);
        w.push_back(0xFFFFFFFF);
        w.push_back(4);
    }
    void Eop(const void* addr, uint32_t data_sel, uint32_t int_sel, uint64_t data) {
        Hdr(0x47, 5);
        w.push_back(0x504); // CacheFlushTs, index 5
        w.push_back(Lo(addr));
        w.push_back((Hi(addr) & 0xFFFF) | (int_sel << 24) | (data_sel << 29));
        w.push_back(static_cast<uint32_t>(data));
        w.push_back(static_cast<uint32_t>(data >> 32));
    }
    void Eos(const void* addr, uint32_t command, uint32_t data) {
        Hdr(0x48, 4);
        w.push_back(0x62F);
        w.push_back(Lo(addr));
        w.push_back((Hi(addr) & 0xFFFF) | (command << 29));
        w.push_back(data);
    }
    void ReleaseMem(const void* addr, uint32_t data_sel, uint32_t int_sel, uint64_t data) {
        Hdr(0x49, 6);
        w.push_back(0x52F);
        w.push_back((int_sel << 24) | (data_sel << 29));
        w.push_back(Lo(addr));
        w.push_back(Hi(addr));
        w.push_back(static_cast<uint32_t>(data));
        w.push_back(static_cast<uint32_t>(data >> 32));
    }
    void WriteData(const void* addr, std::vector<uint32_t> data, uint32_t dst_sel = 5) {
        Hdr(0x37, 3 + static_cast<uint32_t>(data.size()));
        w.push_back(dst_sel << 8 | (1u << 20)); // wr_confirm
        w.push_back(Lo(addr));
        w.push_back(Hi(addr));
        for (uint32_t d : data) {
            w.push_back(d);
        }
    }
    void Semaphore(const void* addr, bool signal, bool write_one) {
        Hdr(0x39, 2);
        w.push_back(Lo(addr) & ~7u);
        w.push_back((Hi(addr) & 0xFF) | (write_one ? 1u << 20 : 0u) | ((signal ? 6u : 7u) << 29));
    }
    void Dma(const void* dst) {
        Hdr(0x50, 6);
        w.push_back(0x40000000); // src_sel data, dst_sel memory
        w.push_back(0x12345678);
        w.push_back(0);
        w.push_back(Lo(dst));
        w.push_back(Hi(dst));
        w.push_back(64);
    }
    void ZpassDump(const void* dst) {
        Hdr(0x46, 3);
        w.push_back(57u | (1u << 8)); // PixelPipeStatDump, ZpassDone index
        w.push_back(Lo(dst));
        w.push_back(Hi(dst));
    }
    void Ib(const std::vector<uint32_t>& target, bool chain) {
        Hdr(0x3F, 3);
        w.push_back(Lo(target.data()));
        w.push_back(Hi(target.data()) & 0xFFFF);
        w.push_back(static_cast<uint32_t>(target.size()) | (chain ? 1u << 20 : 0u));
    }
    // The 64-dword flip marker sceGnmDriver's command builder leaves at the end of a flip DCB:
    // NOP header 0xc03e1000, payload type, then label address / value and event fields.
    void FlipMarker(uint32_t payload, const void* label = nullptr, uint32_t value = 0) {
        const size_t at = w.size();
        w.push_back(0xc03e1000u);
        w.push_back(payload);
        w.push_back(Lo(label));
        w.push_back(Hi(label));
        w.push_back(value);
        w.push_back(0x04); // event type
        w.push_back(0x00);
        while (w.size() < at + 64) {
            w.push_back(0);
        }
    }
    void Nop(uint32_t payload) {
        Hdr(0x10, 2);
        w.push_back(payload);
        w.push_back(0);
    }
    std::span<const uint32_t> span() const {
        return {w.data(), w.size()};
    }
    uint32_t bytes() const {
        return static_cast<uint32_t>(w.size() * 4);
    }
};

constexpr uint32_t kPrepareFlip = 0x68750777u;
constexpr uint32_t kPrepareFlipLabel = 0x68750778u;
constexpr uint32_t kPrepareFlipInterrupt = 0x68750780u;
constexpr uint32_t kPrepareFlipInterruptLabel = 0x68750781u;
constexpr uint32_t kPatchedFlip = 0x68750776u;

// MEM_SEMAPHORE carries a 40-bit address (as on the console): its memory must sit below 1 TiB.
uint64_t* LowMem() {
    static uint64_t* mem = [] {
        for (uint64_t base = 0x20000000ull; base < (1ull << 40); base += 0x10000000ull) {
            void* p = VirtualAlloc(reinterpret_cast<void*>(base), 0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (p != nullptr) {
                return static_cast<uint64_t*>(p);
            }
        }
        return static_cast<uint64_t*>(nullptr);
    }();
    return mem;
}

uint64_t Load64(const void* p) {
    uint64_t v;
    std::memcpy(&v, p, 8);
    return v;
}

// ------------------------------------------------------------------------------------------------ tests

void TestCompletionPackets() {
    alignas(8) static uint64_t mem[32] = {};
    for (auto& m : mem) {
        m = 0xAAAAAAAAAAAAAAAAull;
    }
    Cb cb;
    cb.Pad();
    cb.Draw();
    cb.WaitRegMem(&mem[31], 0x77); // never matches: must not block
    cb.Eop(&mem[0], 1, 2, 0xC0FFEE01u);              // 32-bit + irq
    cb.Eop(&mem[1], 2, 0, 0x0123456789ABCDEFull);    // 64-bit, no irq
    cb.Eop(&mem[2], 3, 0, 0);                        // gpu clock
    cb.Eop(&mem[3], 4, 0, 0);                        // perf counter
    cb.Eop(nullptr, 0, 1, 0);                        // irq only
    cb.Eos(&mem[4], 2, 0xE05E05u);                   // fence
    cb.Eos(&mem[5], 1, 0x00010000u);                 // GDS store: skipped
    cb.ReleaseMem(&mem[6], 2, 2, 0xFEEDFACECAFEBEEFull); // 64-bit + irq
    cb.ReleaseMem(&mem[7], 1, 3, 0x51);              // 32-bit, DataAfterWriteConfirm (no irq)
    cb.ReleaseMem(&mem[8], 5, 0, 0);                 // GDS: skipped
    cb.WriteData(&mem[9], {0x11111111, 0x22222222, 0x33333333});
    cb.Dma(&mem[12]);
    cb.ZpassDump(&mem[13]);
    cb.Draw();

    RecSink sink;
    PG::WalkStats st;
    PG::WalkOptions opt;
    const bool ok = PG::Walk(cb.span(), sink, opt, st);
    CHECK(ok, "walk failed (%llu malformed)", (unsigned long long)st.malformed);
    CHECK(st.malformed == 0, "malformed %llu", (unsigned long long)st.malformed);
    CHECK(sink.Kinds() == "WEWWWEWWEWB", "order %s", sink.Kinds().c_str());
    CHECK((mem[0] & 0xFFFFFFFFu) == 0xC0FFEE01u && (mem[0] >> 32) == 0xAAAAAAAAu, "eop32 %llx",
          (unsigned long long)mem[0]);
    CHECK(mem[1] == 0x0123456789ABCDEFull, "eop64 %llx", (unsigned long long)mem[1]);
    CHECK(mem[2] == sink.clock, "clock %llx", (unsigned long long)mem[2]);
    CHECK(mem[3] == sink.perf, "perf %llx", (unsigned long long)mem[3]);
    CHECK((mem[4] & 0xFFFFFFFFu) == 0xE05E05u, "eos %llx", (unsigned long long)mem[4]);
    CHECK(mem[5] == 0xAAAAAAAAAAAAAAAAull, "gds store touched memory");
    CHECK(mem[6] == 0xFEEDFACECAFEBEEFull, "release64 %llx", (unsigned long long)mem[6]);
    CHECK((mem[7] & 0xFFFFFFFFu) == 0x51, "release32 %llx", (unsigned long long)mem[7]);
    CHECK(mem[8] == 0xAAAAAAAAAAAAAAAAull, "release gds touched memory");
    CHECK(Load64(&mem[9]) == 0x2222222211111111ull && (mem[10] & 0xFFFFFFFFu) == 0x33333333u,
          "write_data %llx %llx", (unsigned long long)mem[9], (unsigned long long)mem[10]);
    CHECK(mem[12] == 0xAAAAAAAAAAAAAAAAull && mem[13] == 0xAAAAAAAAAAAAAAAAull, "dma/query touched memory");
    CHECK(mem[31] == 0xAAAAAAAAAAAAAAAAull, "wait target touched");
    // Write paths: EOP / EOS through the backing, the rest plain.
    int backing = 0, plain = 0;
    for (const auto& e : sink.ev) {
        if (e.kind != 'W') {
            continue;
        }
        const bool eop_eos = e.addr == reinterpret_cast<uint64_t>(&mem[0]) ||
                             e.addr == reinterpret_cast<uint64_t>(&mem[1]) ||
                             e.addr == reinterpret_cast<uint64_t>(&mem[2]) ||
                             e.addr == reinterpret_cast<uint64_t>(&mem[3]) ||
                             e.addr == reinterpret_cast<uint64_t>(&mem[4]);
        CHECK((e.wk == PG::WriteKind::Backing) == eop_eos, "write path at %llx", (unsigned long long)e.addr);
        (e.wk == PG::WriteKind::Backing ? backing : plain)++;
    }
    CHECK(backing == 5 && plain == 2, "backing %d plain %d", backing, plain);
    CHECK(sink.ev[0].bytes == 4 && sink.ev[2].bytes == 8, "sizes %u %u", sink.ev[0].bytes, sink.ev[2].bytes);
    CHECK(st.eop_irqs == 3 && sink.Count('E') == 3, "irqs %llu", (unsigned long long)st.eop_irqs);
    CHECK(st.label_writes == 7, "labels %llu", (unsigned long long)st.label_writes);
    CHECK(st.write_data == 1, "write_data %llu", (unsigned long long)st.write_data);
    CHECK(st.gpu_writes_skipped == 4, "skipped %llu", (unsigned long long)st.gpu_writes_skipped);
    CHECK(st.flips == 0 && sink.Count('F') == 0, "flip in a plain buffer");
}

void TestSemaphores() {
    CHECK(LowMem() != nullptr, "no memory below 1 TiB");
    if (LowMem() == nullptr) {
        return;
    }
    uint64_t* sem = LowMem() + 16;
    sem[0] = 0;
    sem[1] = 5;
    Cb cb;
    cb.Semaphore(&sem[0], true, false); // 0 -> 1
    cb.Semaphore(&sem[0], true, false); // 1 -> 2
    cb.Semaphore(&sem[0], false, false); // wait: 2 -> 1
    cb.Semaphore(&sem[1], true, true);  // write one: 5 -> 1
    cb.Semaphore(&sem[1], false, false); // 1 -> 0
    cb.Semaphore(&sem[1], false, false); // at zero: unmet, no block
    RecSink sink;
    PG::WalkStats st;
    PG::WalkOptions opt;
    CHECK(PG::Walk(cb.span(), sink, opt, st), "semaphore walk failed");
    CHECK(sem[0] == 1 && sem[1] == 0, "semaphores %llu %llu", (unsigned long long)sem[0],
          (unsigned long long)sem[1]);
    CHECK(st.semaphore_signals == 3 && st.semaphore_waits == 2 && st.semaphore_unmet == 1,
          "sem stats %llu %llu %llu", (unsigned long long)st.semaphore_signals,
          (unsigned long long)st.semaphore_waits, (unsigned long long)st.semaphore_unmet);
}

void TestIndirectAndChain() {
    alignas(8) static uint64_t mem[8] = {};
    Cb sub;
    sub.Draw();
    sub.Eop(&mem[0], 1, 2, 7);
    Cb tail; // chained to: replaces the rest of the main buffer
    tail.Eop(&mem[2], 1, 0, 9);
    Cb cb;
    cb.Ib(sub.w, false);
    cb.Eop(&mem[1], 1, 0, 8);
    cb.Ib(tail.w, true);
    cb.Eop(&mem[3], 1, 2, 10); // never reached: after the chain
    RecSink sink;
    PG::WalkStats st;
    PG::WalkOptions opt;
    CHECK(PG::Walk(cb.span(), sink, opt, st), "ib walk failed");
    CHECK(mem[0] == 7 && mem[1] == 8 && mem[2] == 9 && mem[3] == 0, "ib values %llu %llu %llu %llu",
          (unsigned long long)mem[0], (unsigned long long)mem[1], (unsigned long long)mem[2],
          (unsigned long long)mem[3]);
    CHECK(sink.Kinds() == "WEWW", "ib order %s", sink.Kinds().c_str());
    CHECK(st.indirect_buffers == 2, "ib count %llu", (unsigned long long)st.indirect_buffers);

    // Nesting deeper than the limit is refused (and stops there).
    std::vector<Cb> chain(12);
    chain[11].Eop(&mem[4], 1, 0, 1);
    for (int i = 10; i >= 0; --i) {
        chain[i].Ib(chain[i + 1].w, false);
    }
    RecSink deep;
    PG::WalkStats dst;
    CHECK(!PG::Walk(chain[0].span(), deep, opt, dst), "deep nesting accepted");
    CHECK(dst.malformed >= 1 && mem[4] == 0, "deep nesting ran (%llu)", (unsigned long long)dst.malformed);

    // A chain to itself stops at the chain limit.
    Cb loop;
    loop.Hdr(0x3F, 3);
    loop.w.push_back(0);
    loop.w.push_back(0);
    loop.w.push_back(0);
    loop.w[1] = Lo(loop.w.data());
    loop.w[2] = Hi(loop.w.data()) & 0xFFFF;
    loop.w[3] = static_cast<uint32_t>(loop.w.size()) | (1u << 20);
    RecSink ls;
    PG::WalkStats lst;
    CHECK(!PG::Walk(loop.span(), ls, opt, lst) && lst.malformed == 1, "self chain not stopped");
}

void TestFlipMarkers() {
    alignas(8) static uint64_t label[4] = {};
    struct Case {
        uint32_t payload;
        const char* order;
        int irqs;
    };
    const Case cases[] = {
        {kPrepareFlip, "WF", 0},
        {kPrepareFlipLabel, "WFW", 0},
        {kPrepareFlipInterrupt, "WFE", 1},
        {kPrepareFlipInterruptLabel, "WFWE", 1},
    };
    int i = 0;
    for (const Case& c : cases) {
        label[0] = label[1] = 0;
        Cb first;
        first.Draw();
        first.Eop(&label[2], 1, 0, 100 + i);
        Cb last;
        last.Draw();
        last.Eop(&label[0], 1, 0, 0x50 + i); // work done before the flip
        last.FlipMarker(c.payload, &label[1], 0xF11F0 + i);
        const uint32_t* addrs[] = {first.w.data(), last.w.data()};
        const uint32_t sizes[] = {first.bytes(), last.bytes()};
        RecSink sink;
        const PG::WalkStats st = PG::WalkSubmit(2, addrs, sizes, true, sink);
        // Expected: first DCB's EOP write, then the last DCB's EOP write, then flip, then the marker's effects.
        const std::string want = std::string("W") + c.order;
        CHECK(sink.Kinds() == want, "marker %x order %s want %s", c.payload, sink.Kinds().c_str(), want.c_str());
        CHECK(st.flips == 1 && st.flip_marker_missing == 0, "marker %x flips %llu", c.payload,
              (unsigned long long)st.flips);
        CHECK(static_cast<int>(st.eop_irqs) == c.irqs, "marker %x irqs %llu", c.payload,
              (unsigned long long)st.eop_irqs);
        const bool has_label = c.payload == kPrepareFlipLabel || c.payload == kPrepareFlipInterruptLabel;
        CHECK((label[1] == 0xF11F0u + i) == has_label, "marker %x label %llx", c.payload,
              (unsigned long long)label[1]);
        if (has_label) {
            const Ev& lw = sink.ev.back().kind == 'W' ? sink.ev.back() : sink.ev[sink.ev.size() - 2];
            CHECK(lw.bytes == 4, "label size %u", lw.bytes);
            CHECK((lw.wk == PG::WriteKind::Backing) == (c.payload == kPrepareFlipInterruptLabel),
                  "marker %x label write path", c.payload);
        }
        CHECK(st.malformed == 0, "marker %x malformed", c.payload);
        ++i;
    }

    // A flip marker in a plain submit, or in a non-last DCB of a flip submit, does nothing.
    {
        Cb a;
        a.FlipMarker(kPrepareFlipInterruptLabel, &label[3], 0x77);
        const uint32_t* addrs[] = {a.w.data()};
        const uint32_t sizes[] = {a.bytes()};
        RecSink sink;
        const PG::WalkStats st = PG::WalkSubmit(1, addrs, sizes, false, sink);
        CHECK(sink.ev.empty() && st.flips == 0 && label[3] == 0, "marker acted on in a plain submit");

        Cb b;
        b.Draw();
        const uint32_t* addrs2[] = {a.w.data(), b.w.data()};
        const uint32_t sizes2[] = {a.bytes(), b.bytes()};
        RecSink s2;
        const PG::WalkStats st2 = PG::WalkSubmit(2, addrs2, sizes2, true, s2);
        CHECK(s2.Kinds() == "F" && st2.flip_marker_missing == 1 && label[3] == 0,
              "marker in a non-last DCB: %s", s2.Kinds().c_str());
    }
    // Only the first marker flips; a patched marker is ignored.
    {
        Cb a;
        a.Nop(kPatchedFlip);
        a.FlipMarker(kPrepareFlip);
        a.FlipMarker(kPrepareFlipInterrupt);
        const uint32_t* addrs[] = {a.w.data()};
        const uint32_t sizes[] = {a.bytes()};
        RecSink sink;
        const PG::WalkStats st = PG::WalkSubmit(1, addrs, sizes, true, sink);
        CHECK(sink.Kinds() == "F" && st.flips == 1, "second marker: %s", sink.Kinds().c_str());
    }
}

void TestMalformed() {
    alignas(8) static uint64_t mem[4] = {};
    // Truncated packet: header promises more words than the buffer holds.
    Cb a;
    a.Eop(&mem[0], 1, 2, 1);
    a.Eop(&mem[1], 1, 2, 2);
    a.w.resize(a.w.size() - 2);
    RecSink sa;
    PG::WalkStats sta;
    PG::WalkOptions opt;
    CHECK(!PG::Walk(a.span(), sa, opt, sta) && sta.malformed == 1, "truncated accepted");
    CHECK(mem[0] == 1 && mem[1] == 0, "truncated wrote %llu %llu", (unsigned long long)mem[0],
          (unsigned long long)mem[1]);
    // Type-0 packet: stop.
    Cb b;
    b.w.push_back(0x00010000u);
    b.Eop(&mem[2], 1, 0, 3);
    RecSink sb;
    PG::WalkStats stb;
    CHECK(!PG::Walk(b.span(), sb, opt, stb) && mem[2] == 0, "type 0 not stopped");
    // Bad fields are skipped one packet at a time; the rest still runs.
    Cb c;
    c.Eop(&mem[3], 7, 0, 5);        // unknown data_sel
    c.Eop(&mem[3], 1, 1, 5);        // irq-only with data
    c.WriteData(&mem[3], {1}, 0);   // register destination
    c.Eop(&mem[3], 1, 0, 6);
    RecSink sc;
    PG::WalkStats stc;
    CHECK(!PG::Walk(c.span(), sc, opt, stc) && stc.malformed == 3 && mem[3] == 6 && sc.Kinds() == "W",
          "bad fields: malformed %llu kinds %s", (unsigned long long)stc.malformed, sc.Kinds().c_str());
    // Null DCB pointer in a submit.
    const uint32_t* addrs[] = {nullptr};
    const uint32_t sizes[] = {64};
    RecSink sd;
    const PG::WalkStats std_ = PG::WalkSubmit(1, addrs, sizes, false, sd);
    CHECK(std_.malformed == 1 && sd.ev.empty(), "null dcb");
}

bool g_waiter_ok = true;
uint32_t g_waiter_timeout = 0;
bool FakeWaiter(uint32_t timeout_ms) {
    g_waiter_timeout = timeout_ms;
    return g_waiter_ok;
}

void TestPacingAndTotals() {
    CHECK(PG::VblanksPerFlip(0) == 1 && PG::VblanksPerFlip(1) == 2 && PG::VblanksPerFlip(3) == 4 &&
              PG::VblanksPerFlip(-1) == 1,
          "vblanks per flip");
    g_in_resim = false;
    CHECK(!PG::Active(), "active with resim off");
    g_in_resim = true;
    CHECK(PG::Active(), "inactive with resim on");
    g_in_resim = false;

    PG::ResetTotals();
    CHECK(PG::WaitGpuIdle(5), "no waiter: not idle");
    PG::SetGpuIdleWaiter(&FakeWaiter);
    g_waiter_ok = true;
    CHECK(PG::WaitGpuIdle(1234) && g_waiter_timeout == 1234, "waiter not called");
    g_waiter_ok = false;
    CHECK(!PG::WaitGpuIdle(7), "timeout not reported");
    PG::SetGpuIdleWaiter(nullptr);

    PG::WalkStats a;
    a.label_writes = 3;
    a.eop_irqs = 2;
    a.flips = 1;
    PG::CountSubmit(a);
    PG::CountSubmit(a);
    PG::Count(PG::Event::Flip, 2);
    PG::Count(PG::Event::Flip, 2);
    PG::Count(PG::Event::VblankWait);
    PG::Count(PG::Event::SubmitDone);
    const PG::Totals t = PG::GetTotals();
    CHECK(t.submits == 2 && t.walk.label_writes == 6 && t.walk.eop_irqs == 4 && t.walk.flips == 2, "walk totals");
    CHECK(t.flips == 2 && t.vblanks == 4 && t.vblank_waits == 1 && t.submit_dones == 1, "event totals");
    CHECK(t.idle_waits == 3 && t.idle_timeouts == 1, "idle totals %llu %llu", (unsigned long long)t.idle_waits,
          (unsigned long long)t.idle_timeouts);
    PG::ResetTotals();
    const PG::Totals z = PG::GetTotals();
    CHECK(z.submits == 0 && z.walk.label_writes == 0 && z.flips == 0, "reset");
}

// A frame's worth of a typical submit pattern, many times: cost of the walk per re-run frame.
void BenchWalk() {
    alignas(8) static uint64_t mem[4] = {};
    Cb cb;
    for (int i = 0; i < 2000; ++i) {
        cb.Draw();
    }
    cb.Eop(&mem[0], 1, 2, 1);
    cb.FlipMarker(kPrepareFlipInterruptLabel, &mem[1], 2);
    const uint32_t* addrs[] = {cb.w.data()};
    const uint32_t sizes[] = {cb.bytes()};
    RecSink sink;
    const int runs = 200;
    const auto t0 = std::chrono::steady_clock::now();
    for (int r = 0; r < runs; ++r) {
        sink.ev.clear();
        PG::WalkSubmit(1, addrs, sizes, true, sink);
    }
    const double us =
        std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() / runs;
    CHECK(sink.Kinds() == "WEFWE", "bench order %s", sink.Kinds().c_str());
    RESULT("walk_us_per_4000_packet_submit", "%.1f", us);
}

#ifdef PRESENT_GATE_FORK_LAYOUT
// The same packets built with the fork's PM4 structs: the walk must read what the GPU thread reads.
void TestForkLayout() {
    using namespace AmdGpu;
    CHECK(LowMem() != nullptr, "no memory below 1 TiB");
    if (LowMem() == nullptr) {
        return;
    }
    uint64_t* mem = LowMem() + 64;
    std::memset(mem, 0, 8 * sizeof(uint64_t));
    alignas(8) static uint32_t buf[64] = {};
    uint32_t* p = buf;

    auto* eop = reinterpret_cast<PM4CmdEventWriteEop*>(p);
    std::memset(eop, 0, sizeof(*eop));
    eop->header = PM4Type3Header{PM4ItOpcode::EventWriteEop, 4};
    eop->address_lo = Lo(&mem[0]);
    eop->address_hi.Assign(Hi(&mem[0]) & 0xFFFF);
    eop->int_sel.Assign(InterruptSelect::IrqWhenWriteConfirm);
    eop->data_sel.Assign(DataSelect::Data64);
    eop->data_lo = 0x89ABCDEF;
    eop->data_hi = 0x01234567;
    CHECK(eop->Address<u64>() == &mem[0], "fork eop address");
    p += sizeof(PM4CmdEventWriteEop) / 4;

    auto* eos = reinterpret_cast<PM4CmdEventWriteEos*>(p);
    std::memset(eos, 0, sizeof(*eos));
    eos->header = PM4Type3Header{PM4ItOpcode::EventWriteEos, 3};
    eos->address_lo = Lo(&mem[1]);
    eos->address_hi.Assign(Hi(&mem[1]) & 0xFFFF);
    eos->command.Assign(PM4CmdEventWriteEos::Command::SignalFence);
    eos->data = 0xE05;
    p += sizeof(PM4CmdEventWriteEos) / 4;

    auto* rel = reinterpret_cast<PM4CmdReleaseMem*>(p);
    std::memset(rel, 0, sizeof(*rel));
    rel->header = PM4Type3Header{PM4ItOpcode::ReleaseMem, 5};
    rel->int_sel.Assign(InterruptSelect::IrqOnly);
    rel->data_sel.Assign(DataSelect::None);
    p += sizeof(PM4CmdReleaseMem) / 4;
    auto* rel2 = reinterpret_cast<PM4CmdReleaseMem*>(p);
    std::memset(rel2, 0, sizeof(*rel2));
    rel2->header = PM4Type3Header{PM4ItOpcode::ReleaseMem, 5};
    rel2->data_sel.Assign(DataSelect::Data32Low);
    rel2->address_lo = Lo(&mem[2]);
    rel2->address_hi = Hi(&mem[2]);
    rel2->data_lo = 0x5151;
    p += sizeof(PM4CmdReleaseMem) / 4;

    auto* wd = reinterpret_cast<PM4CmdWriteData*>(p);
    wd->header = PM4Type3Header{PM4ItOpcode::WriteData, 3};
    wd->raw = 0x500u; // as PatchFlipRequest writes it
    wd->Address<uintptr_t>(reinterpret_cast<uintptr_t>(&mem[3]));
    wd->data[0] = 0xD0D0;
    p += 5;

    auto* sem = reinterpret_cast<PM4CmdMemSemaphore*>(p);
    std::memset(sem, 0, sizeof(*sem));
    sem->header = PM4Type3Header{PM4ItOpcode::MemSemaphore, 1};
    sem->addr_lo.Assign(Lo(&mem[4]) >> 3);
    sem->addr_hi.Assign(Hi(&mem[4]) & 0xFF);
    sem->sem_sel.Assign(PM4CmdMemSemaphore::Select::SignalSemaphore);
    sem->signal_type.Assign(PM4CmdMemSemaphore::SignalType::Increment);
    CHECK(sem->Address<u64*>() == &mem[4], "fork semaphore address");
    p += sizeof(PM4CmdMemSemaphore) / 4;

    const auto n = static_cast<size_t>(p - buf);
    RecSink sink;
    PG::WalkStats st;
    PG::WalkOptions opt;
    CHECK(PG::Walk(std::span<const uint32_t>{buf, n}, sink, opt, st), "fork layout walk failed (%llu)",
          (unsigned long long)st.malformed);
    CHECK(mem[0] == 0x0123456789ABCDEFull, "fork eop %llx", (unsigned long long)mem[0]);
    CHECK((mem[1] & 0xFFFFFFFF) == 0xE05, "fork eos %llx", (unsigned long long)mem[1]);
    CHECK((mem[2] & 0xFFFFFFFF) == 0x5151, "fork release %llx", (unsigned long long)mem[2]);
    CHECK((mem[3] & 0xFFFFFFFF) == 0xD0D0, "fork write_data %llx", (unsigned long long)mem[3]);
    CHECK(mem[4] == 1, "fork semaphore %llu", (unsigned long long)mem[4]);
    CHECK(sink.Kinds() == "WEWEWBW", "fork order %s", sink.Kinds().c_str());

    // The flip marker as PatchFlipRequest finds it (header 0xc03e1000) and the PrepareFlip payload values.
    CHECK(PM4Type3Header(PM4ItOpcode::Nop, 0x3e).raw == 0xc03e1000u, "marker header");
    CHECK(PM4CmdNop::PayloadType::PrepareFlip == kPrepareFlip &&
              PM4CmdNop::PayloadType::PrepareFlipLabel == kPrepareFlipLabel &&
              PM4CmdNop::PayloadType::PrepareFlipInterrupt == kPrepareFlipInterrupt &&
              PM4CmdNop::PayloadType::PrepareFlipInterruptLabel == kPrepareFlipInterruptLabel &&
              PM4CmdNop::PayloadType::PatchedFlip == kPatchedFlip,
          "marker payloads");
    // PatchFlipRequest's EOP for an interrupt-label marker: data_control 0x22000000 = irq + 32-bit data.
    PM4CmdEventWriteEop pe{PM4Type3Header{PM4ItOpcode::EventWriteEop, 4}};
    pe.data_control = 0x2200'0000u;
    CHECK(pe.int_sel.Value() == InterruptSelect::IrqWhenWriteConfirm && pe.data_sel.Value() == DataSelect::Data32Low,
          "marker eop fields");
}
#endif

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    TestCompletionPackets();
    TestSemaphores();
    TestIndirectAndChain();
    TestFlipMarkers();
    TestMalformed();
    TestPacingAndTotals();
    BenchWalk();
#ifdef PRESENT_GATE_FORK_LAYOUT
    TestForkLayout();
    return Check::Finish("present_gate_check (fork layout)");
#else
    return Check::Finish("present_gate_check");
#endif
}
