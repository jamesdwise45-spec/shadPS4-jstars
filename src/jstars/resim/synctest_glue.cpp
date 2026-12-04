// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "common/logging/log.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "core/libraries/libs.h"
#include "core/libraries/pad/pad.h"
#include "core/tls.h"
#include "jstars/frame_clock.h"
#include "jstars/resim/synctest_glue.h"
#include "jstars/snapshot/boundary.h"
#include "jstars/snapshot/snapshot.h"

namespace JStars::Resim {

namespace {

using Snapshot::Status;

struct Options {
    bool on = false;
    u64 every = 90;
    u64 depth = 8;
    u64 start = 600;
    u64 max_windows = 0; // 0 = no limit
    std::string regions_path;
};

// One pad read as the game saw it on the first pass.
struct PadRead {
    s32 result;
    s32 count;
    std::vector<u8> data; // count * sizeof(OrbisPadData)
};

enum class Phase { Idle, Record, Replay, Off };

struct FrameRecord {
    u64 checksum = 0;
    std::vector<u64> regions;
    std::vector<PadRead> reads; // every pad read of this frame (after the boundary read)
};

struct State {
    Options opt;
    void* pad_read = nullptr;
    Snapshot::RegionSet regions;
    std::vector<std::string> region_names;
    Snapshot::Session session;
    bool configured = false;

    thread_local static bool boundary_pending;

    Phase phase = Phase::Idle;
    u64 frame = 0;        // our frame number (boundaries seen, rewound on resume)
    u64 window_start = 0; // saved frame of the current window
    std::vector<FrameRecord> pass1; // index = frame - window_start
    size_t replay_read = 0;         // next recorded read of the current frame
    u64 windows = 0, passed = 0, failed = 0, refused = 0;
    u64 main_stack_top = 0;
    u64 boundary_rsp = 0;
    bool stack_from_list = false;
};
thread_local bool State::boundary_pending = false;

State& Get() {
    static State s;
    return s;
}

Options ParseOptions() {
    Options o;
    const char* v = std::getenv("JSTARS_SYNCTEST");
    if (v == nullptr || *v == '\0' || std::string_view(v) == "0") {
        return o;
    }
    o.on = true;
    std::stringstream ss(v);
    std::string item;
    while (std::getline(ss, item, ',')) {
        const auto eq = item.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        const std::string k = item.substr(0, eq);
        const u64 n = std::strtoull(item.c_str() + eq + 1, nullptr, 0);
        if (k == "every") {
            o.every = std::max<u64>(n, 2);
        } else if (k == "depth") {
            o.depth = std::clamp<u64>(n, 1, 12);
        } else if (k == "start") {
            o.start = n;
        } else if (k == "windows") {
            o.max_windows = n;
        }
    }
    if (o.every <= o.depth) {
        o.every = o.depth + 1;
    }
    if (const char* r = std::getenv("JSTARS_FIGHTSTATE"); r != nullptr) {
        o.regions_path = r;
    }
    return o;
}

// Main stack: from the boundary rsp up to the main thread's stack top.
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

// Loads the region list and adds the main thread's guest stack above the boundary rsp.
bool Configure(State& s, u64 boundary_rsp) {
    s.boundary_rsp = boundary_rsp;
    std::ifstream in(s.opt.regions_path, std::ios::binary);
    if (!in) {
        LOG_ERROR(Lib_Pad, "jstars synctest: no region list (JSTARS_FIGHTSTATE={})",
                  s.opt.regions_path);
        return false;
    }
    std::stringstream buf;
    buf << in.rdbuf();
    const std::string text = buf.str();
    std::string error;
    const bool json = text.find('{') != std::string::npos;
    const bool ok = json ? s.regions.ParseJson(text, &error, &ResolveRegion, &s)
                         : s.regions.Parse(text, &error);
    if (!ok) {
        LOG_ERROR(Lib_Pad, "jstars synctest: bad region list: {}", error);
        return false;
    }
    // The main thread's guest stack above the pad-read call, if the list did not name it. The host
    // frames below rsp are never part of a snapshot.
    if (!s.stack_from_list) {
        u64 addr = 0, size = 0;
        if (MainStack(boundary_rsp, &addr, &size)) {
            s.main_stack_top = addr + size;
            s.regions.Add("main_stack", reinterpret_cast<void*>(addr), size);
        }
    }
    if (s.regions.Finalize() != Status::Ok) {
        LOG_ERROR(Lib_Pad, "jstars synctest: region list rejected");
        return false;
    }
    for (const auto& r : s.regions.Regions()) {
        s.region_names.push_back(r.name);
    }
    Snapshot::SessionConfig cfg;
    cfg.engine.max_frames = static_cast<u32>(s.opt.depth + 4);
    const Status st = s.session.Configure(s.regions, cfg);
    if (st != Status::Ok) {
        LOG_ERROR(Lib_Pad, "jstars synctest: configure refused: {}", Snapshot::StatusName(st));
        return false;
    }
    LOG_INFO(Lib_Pad,
             "jstars synctest: {} regions, main stack {:#x}-{:#x}, every {} frames, depth {}, "
             "from frame {}",
             s.region_names.size(), boundary_rsp, s.main_stack_top, s.opt.every, s.opt.depth,
             s.opt.start);
    return true;
}

void RecordRead(State& s, const Snapshot::BoundaryFrame* f) {
    auto* data = reinterpret_cast<const u8*>(f->args[1]);
    const s32 count = static_cast<s32>(f->args[2]);
    PadRead r{static_cast<s32>(f->result), count, {}};
    if (data != nullptr && count > 0 && count <= 64) {
        r.data.assign(data, data + count * sizeof(Libraries::Pad::OrbisPadData));
    }
    s.pass1.back().reads.push_back(std::move(r));
}

bool ReplayRead(State& s, Snapshot::BoundaryFrame* f) {
    auto& rec = s.pass1[s.frame - s.window_start];
    if (s.replay_read >= rec.reads.size()) {
        return false; // more reads than on the first pass: the frames already differ
    }
    const auto& r = rec.reads[s.replay_read++];
    auto* data = reinterpret_cast<u8*>(f->args[1]);
    if (data != nullptr && static_cast<s32>(f->args[2]) == r.count && !r.data.empty()) {
        std::memcpy(data, r.data.data(), r.data.size());
    }
    f->result = static_cast<u64>(static_cast<s64>(r.result));
    return true;
}

void Fail(State& s, const std::string& why) {
    ++s.failed;
    LOG_ERROR(Lib_Pad, "jstars synctest: window at frame {} FAILED: {}", s.window_start, why);
}

void EndWindow(State& s) {
    s.phase = Phase::Idle;
    s.pass1.clear();
    s.session.DiscardBefore(s.frame);
    if (s.opt.max_windows != 0 && s.windows >= s.opt.max_windows) {
        s.phase = Phase::Off;
    }
    if (s.windows % 10 == 0 || s.phase == Phase::Off) {
        LOG_INFO(Lib_Pad, "jstars synctest: {} windows, {} passed, {} failed, {} refused",
                 s.windows, s.passed, s.failed, s.refused);
    }
}

// Runs at a frame boundary, after the real pad read.
void OnBoundary(State& s, Snapshot::BoundaryFrame* f) {
    ++s.frame;
    switch (s.phase) {
    case Phase::Off:
        return;
    case Phase::Idle: {
        if (s.frame < s.opt.start || (s.frame - s.opt.start) % s.opt.every != 0) {
            return;
        }
        if (!s.configured) {
            s.configured = Configure(s, f->ctx.rsp);
            if (!s.configured) {
                s.phase = Phase::Off;
                return;
            }
        }
        Snapshot::SaveResult res;
        const Status st = s.session.Save(s.frame, &res, &f->ctx);
        if (st != Status::Ok) {
            ++s.refused;
            LOG_WARNING(Lib_Pad, "jstars synctest: save at frame {} refused: {}", s.frame,
                        Snapshot::StatusName(st));
            return;
        }
        ++s.windows;
        s.window_start = s.frame;
        s.pass1.assign(1, FrameRecord{res.checksum,
                                      {res.region_hashes, res.region_hashes + res.region_count},
                                      {}});
        s.phase = Phase::Record;
        return;
    }
    case Phase::Record: {
        Snapshot::SaveResult res;
        const Status st = s.session.Save(s.frame, &res, &f->ctx);
        if (st != Status::Ok) {
            ++s.refused;
            LOG_WARNING(Lib_Pad, "jstars synctest: save at frame {} refused: {}", s.frame,
                        Snapshot::StatusName(st));
            EndWindow(s);
            return;
        }
        s.pass1.push_back(FrameRecord{res.checksum,
                                      {res.region_hashes, res.region_hashes + res.region_count},
                                      {}});
        if (s.frame - s.window_start < s.opt.depth) {
            return;
        }
        // Rewind to the window start and play it again with the recorded pad data.
        const Snapshot::BoundaryContext* ctx = nullptr;
        const Status ls = s.session.Load(s.window_start, &ctx);
        if (ls != Status::Ok || ctx == nullptr) {
            ++s.refused;
            LOG_WARNING(Lib_Pad, "jstars synctest: load of frame {} refused: {}", s.window_start,
                        Snapshot::StatusName(ls));
            EndWindow(s);
            return;
        }
        const Status rs = Snapshot::RequestResume(f, ctx);
        if (rs != Status::Ok) {
            ++s.refused;
            LOG_ERROR(Lib_Pad, "jstars synctest: resume at frame {} refused: {}", s.window_start,
                      Snapshot::StatusName(rs));
            s.phase = Phase::Off; // memory was already restored; do not continue the test
            return;
        }
        // The guest continues from the window start's pad read: give it that read's data.
        s.frame = s.window_start;
        s.replay_read = 0;
        auto& first = s.pass1.front();
        if (!first.reads.empty()) {
            // The boundary read itself is the first recorded read of the start frame.
            ReplayRead(s, f);
        }
        s.phase = Phase::Replay;
        return;
    }
    case Phase::Replay: {
        s.replay_read = 0;
        const u64 k = s.frame - s.window_start;
        Snapshot::SaveResult res;
        const Status st = s.session.Save(s.frame, &res, &f->ctx);
        if (st != Status::Ok) {
            ++s.refused;
            LOG_WARNING(Lib_Pad, "jstars synctest: replay save at frame {} refused: {}", s.frame,
                        Snapshot::StatusName(st));
            EndWindow(s);
            return;
        }
        const auto& want = s.pass1[k];
        if (res.checksum != want.checksum) {
            std::string which;
            for (u32 i = 0; i < res.region_count && i < want.regions.size(); ++i) {
                if (res.region_hashes[i] != want.regions[i]) {
                    which += (which.empty() ? "" : ", ") +
                             (i < s.region_names.size() ? s.region_names[i] : std::to_string(i));
                }
            }
            Fail(s, "frame " + std::to_string(s.frame) + " (+" + std::to_string(k) +
                        ") differs in " + which);
            EndWindow(s);
            return;
        }
        if (k >= s.opt.depth) {
            ++s.passed;
            EndWindow(s);
        }
        return;
    }
    }
}

void Hook(Snapshot::BoundaryFrame* f, void* user) {
    auto& s = *static_cast<State*>(user);
    // What HOST_CALL does for every HLE function: the guest caller for logs and patches.
    const VAddr previous = Core::g_guest_caller_address;
    Core::g_guest_caller_address = f->ctx.rip;
    State::boundary_pending = false;
    f->result = Snapshot::CallWithFrameArgs(s.pad_read, f);
    Core::g_guest_caller_address = previous;

    const bool boundary = State::boundary_pending;
    State::boundary_pending = false;
    if (boundary) {
        OnBoundary(s, f);
        if (s.phase == Phase::Record && !s.pass1.empty()) {
            RecordRead(s, f);
        }
        return;
    }
    // Non-boundary reads of the main thread inside a window.
    if (s.phase == Phase::Record && !s.pass1.empty() &&
        Libraries::Kernel::g_curthread != nullptr) {
        RecordRead(s, f);
    } else if (s.phase == Phase::Replay) {
        if (!ReplayRead(s, f)) {
            Fail(s, "frame " + std::to_string(s.frame) + " read the pad more often");
            EndWindow(s);
        }
    }
}

} // namespace

bool Enabled() {
    static const bool on = [] {
        auto& s = Get();
        s.opt = ParseOptions();
        return s.opt.on;
    }();
    return on;
}

void RegisterPadRead(Core::Loader::SymbolsResolver* sym, void* pad_read_fn) {
    auto& s = Get();
    s.pad_read = pad_read_fn;
    Snapshot::SetBoundaryPassthrough(pad_read_fn);
    Snapshot::SetBoundaryHook(&Hook, &s);
    LinkSymbolImpl(sym, "q1cHNfGycLI", "libScePad", 1, "libScePad",
                   reinterpret_cast<u64>(&jstars_snapshot_boundary_thunk),
                   Core::Loader::SymbolType::Function);
    LOG_INFO(Lib_Pad, "jstars synctest: pad read goes through the boundary thunk");
}

void NoteBoundary() {
    State::boundary_pending = true;
}

} // namespace JStars::Resim
