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
#include <cstdio>
#include <string>
#include <vector>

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
    CHECK(Describe(off) == "early=0 present=config images=stock pace=2/20", "%s", Describe(off).c_str());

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
    CHECK(Describe(all) == "early=1 present=immediate images=min pace=2/20", "%s", Describe(all).c_str());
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

void TestPaceParse() {
    const Config d = ParseMap({});
    CHECK(d.pace_margin_ms == 2.0 && d.pace_lead_ms == 20.0, "pacing defaults 2 / 20 ms");
    const Config m = ParseMap({{"JSTARS_LOWLAT_PACE_MARGIN", "4"}, {"JSTARS_LOWLAT_PACE_LEAD", "16.5"}});
    CHECK(m.pace_margin_ms == 4.0 && m.pace_lead_ms == 16.5, "explicit values");
    CHECK(Describe(m) == "early=0 present=config images=stock pace=4/16.5", "%s", Describe(m).c_str());
    const Config o = ParseMap({{"JSTARS_LOWLAT_PACE_MARGIN", "off"}, {"JSTARS_LOWLAT_PACE_LEAD", "-1"}});
    CHECK(o.pace_margin_ms < 0 && o.pace_lead_ms < 0, "off / negative = off");
    const Config z = ParseMap({{"JSTARS_LOWLAT_PACE", "0"}, {"JSTARS_LOWLAT_PACE_MARGIN", "3"}});
    CHECK(z.pace_margin_ms < 0 && z.pace_lead_ms < 0, "PACE=0 turns both off");
    CHECK(Describe(z) == "early=0 present=config images=stock pace=off/off", "%s", Describe(z).c_str());
    const Config j = ParseMap({{"JSTARS_LOWLAT_PACE_MARGIN", "2ms"}, {"JSTARS_LOWLAT_PACE_LEAD", "99999"}});
    CHECK(j.pace_margin_ms == 2.0 && j.pace_lead_ms == 20.0, "junk keeps the default");
}

void TestPacedPresentTime() {
    const double P = 1000.0 / 30.0;
    Config c; // 2 / 20
    CHECK(PacedPresentTime(c, 100, -1, -1, P) == 100, "nothing known: present when ready");
    // Margin: previous present at 90 -> no sooner than 90 + 31.33.
    CHECK(std::fabs(PacedPresentTime(c, 100, 90, -1, P) - (90 + P - 2)) < 1e-9, "held to previous + period - margin");
    CHECK(PacedPresentTime(c, 130, 90, -1, P) == 130, "already a period after: no hold");
    // Lead: last slot at 80 -> this frame's slot 113.33 -> no sooner than 93.33.
    CHECK(std::fabs(PacedPresentTime(c, 85, -1, 80, P) - (80 + P - 20)) < 1e-9, "held to slot - lead");
    CHECK(PacedPresentTime(c, 100, -1, 80, P) == 100, "ready after slot - lead: no hold");
    // Both: the later bound wins.
    CHECK(std::fabs(PacedPresentTime(c, 85, 70, 80, P) - std::max(70 + P - 2, 80 + P - 20)) < 1e-9, "later bound");
    // Off switches.
    Config off;
    off.pace_margin_ms = -1;
    off.pace_lead_ms = -1;
    CHECK(PacedPresentTime(off, 85, 84, 80, P) == 85, "pacing off: present when ready");
    // A lead above the period is clamped to the period (60 fps flips): never before the previous slot.
    Config big;
    big.pace_margin_ms = -1;
    big.pace_lead_ms = 50;
    CHECK(PacedPresentTime(big, 10, -1, 20, P) == 20, "lead clamped to the period");
    CHECK(PacedPresentTime(c, 5, -1, 0, 0) == 5, "no period: no pacing");
}

// Replays the worker's rule over a frame sequence: present = min(PacedPresentTime(...), own slot), like
// LowLatWorker::Pace (the hold ends when the frame's own slot comes). ready[i] = GPU done of frame i, slot[i] its slot.
std::vector<double> Replay(const Config& c, const std::vector<double>& ready, const std::vector<double>& slot,
                           double P) {
    std::vector<double> out;
    double last = -1;
    for (size_t i = 0; i < ready.size(); ++i) {
        const double last_slot = slot[i] - P;
        double t = PacedPresentTime(c, ready[i], last, last_slot, P);
        t = std::max(ready[i], std::min(t, slot[i]));
        out.push_back(t);
        last = t;
    }
    return out;
}

// The pipeline as measured, relative to the frame boundary B where the probe sees the reaction in the game state:
//   flips submitted at B - 3.9 ms and B + 29.4 ms (run 20261204-092534: 6.8 ms after the previous slot),
//   emulated flip slots every 33.33 ms at B + 22.6 + k * 33.33; stock presents at the first slot after the submit,
//   early present at submit + GPU work. GPU work measured in the early run 20261204-110258: submit -> GPU done
//   7.0 ms p50, GPU done -> present 0.3 ms (the first model assumed 2 ms and predicted 88 -> 63.5; the real A/B was
//   92.5 -> 73.7, an 18.9 ms saving; this model gives 19.2).
void TestTimelineModel() {
    const double period = 1000.0 / 30.0;
    const double slot0 = 22.6;
    const double gpu_ms = 7.0 + 0.3;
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
    RESULT("saving_ms", "%.1f", stock_present[1] - early_present[1]);
    CHECK(std::fabs((stock_present[1] - early_present[1]) - 18.9) < 1.0, "saving matches the real A/B (18.9 ms)");

    // Steady state (every frame like the reaction frame): pacing at several margin / lead pairs. The reaction frame is
    // ready 18.6 ms before its slot, so a lead up to ~18 ms and any margin cost nothing; a smaller lead holds it.
    const struct {
        double margin, lead;
    } pairs[] = {{2, 20}, {1, 20}, {4, 20}, {2, 16}, {2, 12}, {2, -1}, {-1, -1}};
    std::vector<double> ready, slot;
    for (int k = 0; k < 8; ++k) {
        ready.push_back(early_present[1] + k * period);
        slot.push_back(slots[1] + k * period);
    }
    for (const auto& pr : pairs) {
        Config c;
        c.pace_margin_ms = pr.margin;
        c.pace_lead_ms = pr.lead;
        const auto t = Replay(c, ready, slot, period);
        const double p = t.back() - (slot.back() - slots[1]); // the reaction frame's present, steady state
        char key[64];
        std::snprintf(key, sizeof key, "paced_p50_ms_margin%g_lead%g", pr.margin, pr.lead);
        RESULT(key, "%.1f", press_to_boundary + p);
        if (pr.lead < 0 || pr.lead >= slots[1] - early_present[1]) {
            CHECK(std::fabs(p - early_present[1]) < 1e-6, "no hold in the steady state (margin %g lead %g)", pr.margin,
                  pr.lead);
        } else {
            CHECK(std::fabs(p - (slots[1] - pr.lead)) < 1e-6, "held to slot - lead (lead %g)", pr.lead);
        }
    }
}

// Menus / loading (run 20261204-115439, all sections before the fight): the game submits right after a slot
// (submit -> slot 32.8 ms p50) and the frame is ready 31.4 ms before its slot, so the 20 ms lead holds it
// 31.4 - 20 = 11.4 ms (measured hold_ms p50 11.7, replay of run 110258: 11.0). In the fight the frame is ready
// 18.8 ms before its slot and nothing is held (measured hold p50 0.0 in the probe section). The menu hold is the
// price of the smooth menu cadence: replayed on 110258's pre-fight frames, >36.7 ms frames 197 unpaced -> 8 at 2/20.
void TestMenuSteadyState() {
    const double P = 1000.0 / 30.0;
    const Config c; // 2 / 20
    const double ready_before_slot[2] = {31.4, 18.8}; // menu, fight
    const double expect_hold[2] = {31.4 - 20.0, 0.0};
    const char* names[2] = {"menu_hold_ms", "fight_hold_ms"};
    for (int k = 0; k < 2; ++k) {
        std::vector<double> ready, slot;
        for (int i = 0; i < 10; ++i) {
            slot.push_back(100.0 + i * P);
            ready.push_back(slot.back() - ready_before_slot[k]);
        }
        const auto t = Replay(c, ready, slot, P);
        const double hold = t.back() - ready.back();
        RESULT(names[k], "%.1f", hold);
        CHECK(std::fabs(hold - expect_hold[k]) < 1e-6, "%s: hold %.2f, expected %.2f", names[k], hold,
              expect_hold[k]);
        CHECK(t.back() <= slot.back(), "never past the slot");
    }
}

// A jittery submit pattern like the 2P pair (HITCH_REGRESSION_803c86d.md): mostly 6.8 ms after the previous slot, every
// 7th frame 15 ms late (still before its slot), every 13th 40 ms late (misses its slot). Unpaced early present shows
// 50+ ms then <25 ms frame pairs; paced never shows a frame sooner than period - margin after the previous one, never
// later than its slot, and holds nothing on the regular frames.
void TestJitterReplay() {
    const double P = 1000.0 / 30.0;
    std::vector<double> ready, slot;
    double slot_t = 0;
    for (int i = 0; i < 200; ++i) {
        double late = (i % 7 == 3) ? 15.0 : 0.0;
        double r = slot_t - P + 6.8 + 7.3 + late; // previous slot + submit gap + GPU
        if (i % 13 == 5) {
            r += 40.0; // misses its slot: its slot is the next one
        }
        while (slot_t < r) {
            slot_t += P;
        }
        ready.push_back(r);
        slot.push_back(slot_t);
        slot_t += P;
    }
    Config off;
    off.pace_margin_ms = -1;
    off.pace_lead_ms = -1;
    const Config on; // defaults 2 / 20
    const auto u = Replay(off, ready, slot, P);
    const auto p = Replay(on, ready, slot, P);
    int u_short = 0, p_short = 0, u_late = 0, p_late = 0, later_than_slot = 0, held_regular = 0;
    double u_lat = 0, p_lat = 0;
    for (size_t i = 1; i < ready.size(); ++i) {
        const double ui = u[i] - u[i - 1], pi = p[i] - p[i - 1];
        u_short += ui < 25.0;
        p_short += pi < P - on.pace_margin_ms - 1e-6;
        u_late += ui > 36.7;
        p_late += pi > 36.7;
        later_than_slot += p[i] > slot[i] + 1e-9;
        u_lat += u[i] - ready[i];
        p_lat += p[i] - ready[i];
        const bool regular = (i % 7 != 3) && (i % 13 != 5) && ((i - 1) % 7 != 3) && ((i - 1) % 13 != 5);
        held_regular += regular && (p[i] - ready[i]) > 1e-6 && i > 20;
    }
    CHECK(u_short > 10, "unpaced shows short frames (%d)", u_short);
    CHECK(p_short == 0, "paced: no frame sooner than period - margin (%d)", p_short);
    CHECK(p_late < u_late, "paced: fewer long frames (%d vs %d)", p_late, u_late);
    CHECK(later_than_slot == 0, "never later than the slot");
    RESULT("jitter_short_unpaced", "%d", u_short);
    RESULT("jitter_short_paced", "%d", p_short);
    RESULT("jitter_over_36_7_unpaced", "%d", u_late);
    RESULT("jitter_over_36_7_paced", "%d", p_late);
    RESULT("jitter_mean_hold_ms", "%.2f", (p_lat - u_lat) / double(ready.size() - 1));
    RESULT("jitter_regular_frames_held", "%d", held_regular);
}

} // namespace

int main() {
    TestParse();
    TestPresentEarly();
    TestImages();
    TestStageLogStockOrder();
    TestStageLogEarlyOrder();
    TestStageLogBounded();
    TestPaceParse();
    TestPacedPresentTime();
    TestTimelineModel();
    TestJitterReplay();
    TestMenuSteadyState();
    return Check::Finish("lowlat_test");
}
