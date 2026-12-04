// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>

#include "common/logging/log.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "core/libraries/libs.h"
#include "core/libraries/pad/pad.h"
#include "core/tls.h"
#include "jstars/net/game_link.h"
#include "jstars/resim/resim_driver.h"
#include "jstars/resim/resim_link.h"
#include "jstars/resim/synctest_glue.h"
#include "jstars/snapshot/boundary.h"
#include "jstars/snapshot/snapshot.h"

namespace JStars::Resim::Link {

namespace {

using Snapshot::Status;

enum class Phase { Start, Running, Off };

struct State {
    Phase phase = Phase::Start;
    Snapshot::RegionSet regions;
    Snapshot::Session snap;
    std::unique_ptr<Driver> driver;
    u64 main_stack_top = 0;
    u64 boundary_rsp = 0;
    bool stack_from_list = false;
    std::chrono::steady_clock::time_point last_wait_log{};
    u64 last_stats_frame = 0;
};

State& Get() {
    static State s;
    return s;
}

// Main stack: from the boundary rsp up to the main thread's stack top (as in the synctest).
bool MainStack(u64 rsp, u64* addr, u64* size) {
    auto* t = Libraries::Kernel::g_curthread;
    if (t == nullptr || t->attr.stackaddr_attr == nullptr) {
        return false;
    }
    const u64 top = reinterpret_cast<u64>(t->attr.stackaddr_attr) + t->attr.stacksize_attr;
    if (rsp >= top || top - rsp >= (64ull << 20)) {
        return false;
    }
    *addr = rsp;
    *size = top - rsp;
    return true;
}

bool ResolveRegion(void* ctx, std::string_view, std::string_view kind, u64* addr, u64* size) {
    auto* s = static_cast<State*>(ctx);
    if (kind == "main_stack" && MainStack(s->boundary_rsp, addr, size)) {
        s->stack_from_list = true;
        s->main_stack_top = *addr + *size;
        return true;
    }
    return false;
}

// Loads the fight-state region list (+ the main thread's guest stack above the boundary rsp) and
// configures the snapshot session. Returns an empty string or the reason it failed.
std::string Configure(State& s, u64 boundary_rsp) {
    s.boundary_rsp = boundary_rsp;
    const char* path = std::getenv("JSTARS_FIGHTSTATE");
    if (path == nullptr || *path == '\0') {
        return "Netplay stopped: JSTARS_FIGHTSTATE (the fight-state region list) is not set.";
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return "Netplay stopped: the fight-state region list could not be read.";
    }
    std::stringstream buf;
    buf << in.rdbuf();
    const std::string text = buf.str();
    std::string error;
    const bool json = text.find('{') != std::string::npos;
    const bool ok = json ? s.regions.ParseJson(text, &error, &ResolveRegion, &s)
                         : s.regions.Parse(text, &error);
    if (!ok) {
        LOG_ERROR(Lib_Pad, "jstars resim: bad region list: {}", error);
        return "Netplay stopped: the fight-state region list is not valid.";
    }
    if (!s.stack_from_list) {
        u64 addr = 0, size = 0;
        if (MainStack(boundary_rsp, &addr, &size)) {
            s.main_stack_top = addr + size;
            s.regions.Add("main_stack", reinterpret_cast<void*>(addr), size);
        }
    }
    if (s.regions.Finalize() != Status::Ok) {
        return "Netplay stopped: the fight-state region list is not valid.";
    }
    Snapshot::SessionConfig cfg;
    // Every netcore slot plus the frames saved for checksums since the oldest slot.
    cfg.engine.max_frames = static_cast<u32>(Net::GameLink::ResimWindow() + 4 + 8);
    const Status st = s.snap.Configure(s.regions, cfg);
    if (st != Status::Ok) {
        LOG_ERROR(Lib_Pad, "jstars resim: snapshot configure refused: {}", Snapshot::StatusName(st));
        return "Netplay stopped: the fight-state region list is not valid.";
    }
    LOG_INFO(Lib_Pad, "jstars resim: {} regions ({} bytes), main stack {:#x}-{:#x}, window {}",
             s.regions.Regions().size(), s.regions.IncludedBytes(), boundary_rsp, s.main_stack_top,
             Net::GameLink::ResimWindow());
    return {};
}

void LogStats(State& s, bool force) {
    const auto& st = s.driver->Stats();
    if (!force && st.frames - s.last_stats_frame < 1800) {
        return;
    }
    s.last_stats_frame = st.frames;
    LOG_INFO(Lib_Pad,
             "jstars resim: {} frames, {} re-run, {} rewinds (max depth {}), {} saves, {} checksums",
             st.frames, st.resim_frames, st.rewinds, st.max_rewind_depth, st.saves, st.checksums);
}

// Runs after the real pad read, on every read of every thread.
void Hook(Snapshot::BoundaryFrame* f, void* user) {
    auto& s = *static_cast<State*>(user);
    // What HOST_CALL does for every HLE function: the guest caller for logs and patches.
    const VAddr previous = Core::g_guest_caller_address;
    Core::g_guest_caller_address = f->ctx.rip;
    f->result = Snapshot::CallBoundaryPassthrough(f); // this entry's import (Read or ReadState)
    Core::g_guest_caller_address = previous;

    int player = -1;
    if (!Net::GameLink::TakeBoundary(&player) || s.phase == Phase::Off) {
        return; // not a frame boundary: GameLink already applied this frame's inputs
    }
    auto& source = Net::GameLink::ResimSource();
    if (s.phase == Phase::Start) {
        const std::string why = Configure(s, f->ctx.rsp);
        if (!why.empty()) {
            LOG_ERROR(Lib_Pad, "jstars resim: {}", why);
            source.Abort(why);
            s.phase = Phase::Off;
            return;
        }
        s.driver = std::make_unique<Driver>(s.snap, source);
        s.phase = Phase::Running;
    }
    s.snap.Prewake();
    if (s.snap.Fp().CheckCurrent() != Status::Ok) {
        s.driver->Fail(Driver::RefusalText(Status::FpControlMismatch));
    }
    for (;;) {
        const Driver::Result r = s.driver->Boundary(f, Net::GameLink::LocalInput());
        switch (r.kind) {
        case Driver::Kind::Run: {
            Net::GameLink::SetFrameInputs(r.inputs);
            // This call's buffer and sample count, also when the thunk resumes an earlier
            // frame's pad read (the guest reads the same buffer at the same stack position).
            // scePadRead returns the count; scePadReadState returns ORBIS_OK for one sample.
            auto* data =
                reinterpret_cast<Libraries::Pad::OrbisPadData*>(Snapshot::BoundaryPadData(f));
            const int count = Snapshot::BoundaryPadSamples(f);
            if (player == 0 || player == 1) {
                Net::GameLink::ApplyInput(r.inputs[player], data, count);
            }
            if (!r.resim) {
                LogStats(s, false);
            }
            return;
        }
        case Driver::Kind::Ended:
            LOG_WARNING(Lib_Pad, "jstars resim: match ended: {}", s.driver->EndText());
            LogStats(s, true);
            s.phase = Phase::Off;
            return;
        case Driver::Kind::Wait:
        case Driver::Kind::Handshaking: {
            const auto now = std::chrono::steady_clock::now();
            if (now - s.last_wait_log > std::chrono::seconds(5)) {
                s.last_wait_log = now;
                LOG_INFO(Lib_Pad, "jstars resim: {}",
                         r.kind == Driver::Kind::Handshaking
                             ? "waiting for the other player"
                             : "waiting for the other player's input");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            break;
        }
        }
    }
}

} // namespace

bool Enabled() {
    return !JStars::Resim::Enabled() && Net::GameLink::Enabled() &&
           Net::GameLink::ResimWindow() > 0;
}

void RegisterPadRead(Core::Loader::SymbolsResolver* sym, const PadReadFns& fns) {
    auto& s = Get();
    const int n = JStars::Resim::RegisterPadImports(sym, fns, &Hook, &s);
    Net::GameLink::AttachResim();
    LOG_INFO(Lib_Pad,
             "jstars resim: pad read goes through the boundary thunk ({} imports, window {})", n,
             Net::GameLink::ResimWindow());
}

void RegisterPadRead(Core::Loader::SymbolsResolver* sym, void* pad_read_fn) {
    Link::RegisterPadRead(sym, PadReadFns{pad_read_fn, nullptr, nullptr});
}

} // namespace JStars::Resim::Link
