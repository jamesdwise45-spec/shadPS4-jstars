// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Low-latency present switches (jstars/gfx/lowlat.*): everything off by default; the switch parsing; an early present
// only for a real frame that is next in line and never for a re-run frame; swapchain image counts (stock min+1, "min",
// explicit, clamped) and a frame pool that never drops below stock; the per-frame stage log writes rows in flip order
// once both the host present and the guest flip slot happened, in either order, and does not grow without bound.
// Also a small timeline model of the measured stock pipeline (run 20261204-092534-latency_probe) to show what the early
// present moves and what it leaves alone (RESULT lines).
//   build: cl /std:c++20 /EHsc /I src src\jstars\gfx\lowlat.cpp src\jstars\gfx\tests\lowlat_test.cpp

#include <cmath>
#include <map>
#include <string>

#include "jstars/gfx/lowlat.h"
#include "jstars/gfx/tests/check.h"

using namespace JStars::LowLat;

namespace {

Config ParseMap(const std::map<std::string, std::string>& m) {
    return Parse([&](const char* name) {
        const auto it = m.find(name);
        return it == m.end() ? std::string() : it->second;
    });
}

void TestParse() {
    const Config off = ParseMap({});
    CHECK(!off.early, "early off by default");
    CHECK(off.present_mode == PresentMode::Config, "present mode untouched by default");
    CHECK(!off.images_min && off.images == 0, "image count untouched by default");
    CHECK(Describe(off) == "early=0 present=config images=stock", "%s", Describe(off).c_str());

    CHECK(ParseMap({{"JSTARS_LOWLAT_EARLY", "1"}}).early, "early=1");
    CHECK(ParseMap({{"JSTARS_LOWLAT_EARLY", "on"}}).early, "early=on");
    CHECK(!ParseMap({{"JSTARS_LOWLAT_EARLY", "0"}}).early, "early=0");
    CHECK(!ParseMap({{"JSTARS_LOWLAT_EARLY", "banana"}}).early, "unknown value is off");

    CHECK(ParseMap({{"JSTARS_LOWLAT_PRESENT", "Immediate"}}).present_mode == PresentMode::Immediate, "immediate");
    CHECK(ParseMap({{"JSTARS_LOWLAT_PRESENT", "mailbox"}}).present_mode == PresentMode::Mailbox, "mailbox");
    CHECK(ParseMap({{"JSTARS_LOWLAT_PRESENT", "fifo"}}).present_mode == PresentMode::Fifo, "fifo");
    CHECK(ParseMap({{"JSTARS_LOWLAT_PRESENT", "fifo_relaxed"}}).present_mode == PresentMode::FifoRelaxed, "relaxed");
    CHECK(ParseMap({{"JSTARS_LOWLAT_PRESENT", "1"}}).present_mode == PresentMode::Config, "no mode named: config");

    CHECK(ParseMap({{"JSTARS_LOWLAT_IMAGES", "min"}}).images_min, "images=min");
    CHECK(ParseMap({{"JSTARS_LOWLAT_IMAGES", "1"}}).images_min, "images=1 means the minimum");
    CHECK(ParseMap({{"JSTARS_LOWLAT_IMAGES", "3"}}).images == 3, "images=3");
    CHECK(ParseMap({{"JSTARS_LOWLAT_IMAGES", "x9"}}).images == 0, "junk ignored");
    CHECK(ParseMap({{"JSTARS_LOWLAT_IMAGES", "99999999999"}}).images == 0, "huge ignored");

    const Config all = ParseMap(
        {{"JSTARS_LOWLAT_EARLY", "1"}, {"JSTARS_LOWLAT_PRESENT", "immediate"}, {"JSTARS_LOWLAT_IMAGES", "min"}});
    CHECK(Describe(all) == "early=1 present=immediate images=min", "%s", Describe(all).c_str());
}

void TestPresentEarly() {
    Config c;
    CHECK(!PresentEarly(c, 0, 0, false), "switch off: never early");
    c.early = true;
    CHECK(PresentEarly(c, 0, 0, false), "next in line: early");
    CHECK(PresentEarly(c, 2, 0, false), "any display buffer");
    CHECK(!PresentEarly(c, 0, 1, false), "a flip queued before it: stock (keeps the display order)");
    CHECK(!PresentEarly(c, -1, 0, false), "blank flip: stock");
    CHECK(!PresentEarly(c, 0, 0, true), "re-run frame: never");
}

void TestImages() {
    Config c;
    CHECK(SwapchainImages(c, 2, 8) == 3, "stock min+1");
    CHECK(SwapchainImages(c, 2, 0) == 3, "stock, no max");
    CHECK(SwapchainImages(c, 3, 3) == 3, "stock clamped to max");
    c.images_min = true;
    CHECK(SwapchainImages(c, 2, 8) == 2, "min");
    CHECK(SwapchainImages(c, 0, 0) == 1, "never zero");
    c.images_min = false;
    c.images = 1;
    CHECK(SwapchainImages(c, 2, 8) == 2, "explicit below min -> min");
    c.images = 16;
    CHECK(SwapchainImages(c, 2, 8) == 8, "explicit above max -> max");
    c.images = 4;
    CHECK(SwapchainImages(c, 2, 0) == 4, "explicit");

    CHECK(FramePool(3, 2, 8) == 3, "stock pool == images");
    CHECK(FramePool(2, 2, 8) == 3, "smaller swapchain keeps the stock pool");
    CHECK(FramePool(4, 2, 8) == 4, "driver gave more images: pool follows");
}

void TestStageLogStockOrder() {
    // Stock path: present, then slot, for each frame in order.
    StageLog log;
    for (std::uint64_t seq = 1; seq <= 3; ++seq) {
        const double t = 100.0 * double(seq);
        log.Submit(seq, t);
        log.GpuDone(seq, t + 2);
        FrameStage& f = log.Present(seq, t + 26, 0.4, 2 * seq, false);
        f.pad_reads = 2;
        CHECK(log.TakeReady().empty(), "not ready before the slot (seq %llu)", (unsigned long long)seq);
        log.Slot(seq, t + 26.5);
        const auto rows = log.TakeReady();
        CHECK(rows.size() == 1, "one row per frame, got %zu", rows.size());
        if (!rows.empty()) {
            CHECK(rows[0].seq == seq, "row seq");
            CHECK(rows[0].submit == t && rows[0].gpu_done == t + 2 && rows[0].present == t + 26 &&
                      rows[0].slot == t + 26.5 && !rows[0].early && rows[0].pad_reads == 2,
                  "fields kept");
        }
    }
    CHECK(log.Pending() == 0, "nothing left");
}

void TestStageLogEarlyOrder() {
    // Early path: frame 2 is presented (worker) before frame 1's slot; frame 1 slot, then 2's present, then 2's slot.
    StageLog log;
    log.Submit(1, 0);
    log.Submit(2, 33);
    log.Present(1, 3, 0.3, 0, true);
    log.Present(2, 36, 0.3, 2, true);
    CHECK(log.TakeReady().empty(), "no slot yet: nothing to write");
    log.Slot(2, 59); // out of order on purpose: 2's slot before 1's must not write 2 first
    CHECK(log.TakeReady().empty(), "frame 1 still open: frame 2 waits");
    log.Slot(1, 26);
    const auto rows = log.TakeReady();
    CHECK(rows.size() == 2 && rows[0].seq == 1 && rows[1].seq == 2, "flip order");
    if (rows.size() == 2) {
        CHECK(rows[0].early && rows[0].present < rows[0].slot, "early frame presented before its slot");
    }

    // Records created by a later stage first (telemetry started mid-flight) still order by seq.
    StageLog l2;
    l2.Present(5, 10, 0.1, 0, false);
    l2.Submit(4, 1);
    l2.Present(4, 5, 0.1, 0, false);
    l2.Slot(4, 6);
    l2.Slot(5, 11);
    const auto r2 = l2.TakeReady();
    CHECK(r2.size() == 2 && r2[0].seq == 4 && r2[1].seq == 5, "seq order with late-created records");
}

void TestStageLogBounded() {
    // A presented frame whose slot never comes (port closed) and submitted-only frames do not pile up.
    StageLog log;
    log.Present(1, 0, 0.1, 0, true); // never slotted
    for (std::uint64_t seq = 2; seq < 2 + StageLog::kMaxPending + 10; ++seq) {
        log.Submit(seq, double(seq));
    }
    const auto rows = log.TakeReady();
    CHECK(log.Pending() <= StageLog::kMaxPending, "bounded, pending %zu", log.Pending());
    CHECK(rows.size() == 1 && rows[0].seq == 1 && !rows[0].slotted, "the presented one is written incomplete");
    const auto rest = log.TakeAll();
    CHECK(rest.empty(), "submitted-only frames are not rows");
}

// The stock pipeline as measured in run 20261204-092534-latency_probe (fight section, frames 6100-7200), relative to
// the frame boundary B where the probe sees the reaction in the game state (the pad read that starts the next frame):
//   flip submitted at B - 3.9 ms (render of the frame that just ended) and B + 29.4 ms (the next one),
//   emulated flip slots every 33.33 ms at B + 22.6 + k * 33.33,
//   the stock present happens at the first slot after the submit.
// Early present moves the host present to submit + GPU time; the slots (what the guest sees) do not move.
void TestTimelineModel() {
    const double period = 1000.0 / 30.0;
    const double slot0 = 22.6;
    const double gpu_ms = 2.0; // game GPU work + presenter copy after the submit (assumed; perf.csv gpu_done_ms gives it)
    const double submits[2] = {-3.9, 29.4};
    double stock_present[2], early_present[2], slots[2];
    for (int i = 0; i < 2; ++i) {
        double s = slot0 - period;
        while (s < submits[i]) {
            s += period;
        }
        slots[i] = s;
        stock_present[i] = s;
        early_present[i] = submits[i] + gpu_ms;
    }
    CHECK(std::fabs(stock_present[0] - 22.6) < 0.01, "stock lower-bound present B+22.6");
    CHECK(std::fabs(stock_present[1] - 55.93) < 0.01, "stock reaction present B+55.9");
    CHECK(slots[0] == stock_present[0] && slots[1] == stock_present[1], "guest slots == stock presents");
    CHECK(early_present[0] < slots[0] && early_present[1] < slots[1], "early present before the slot");
    const double press_to_boundary = 32.1; // the press is read at the boundary before (1 game frame)
    RESULT("stock_p50_ms", "%.1f", press_to_boundary + stock_present[1]);
    RESULT("early_p50_ms", "%.1f", press_to_boundary + early_present[1]);
    RESULT("stock_lower_bound_ms", "%.1f", press_to_boundary + stock_present[0]);
    RESULT("early_lower_bound_ms", "%.1f", press_to_boundary + early_present[0]);
    RESULT("saving_ms", "%.1f", stock_present[1] - early_present[1]);
    CHECK(stock_present[1] - early_present[1] > 20.0, "saving above 20 ms");
}

} // namespace

int main() {
    TestParse();
    TestPresentEarly();
    TestImages();
    TestStageLogStockOrder();
    TestStageLogEarlyOrder();
    TestStageLogBounded();
    TestTimelineModel();
    return Check::Finish("lowlat_test");
}
