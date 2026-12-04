// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include <deque>

#include "common/assert.h"
#include "common/debug.h"
#include "common/thread.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "core/libraries/kernel/time.h"
#include "core/libraries/videoout/driver.h"
#include "core/libraries/videoout/videoout_error.h"
#include "imgui/renderer/imgui_core.h"
#include "jstars/frame_clock.h"
#include "jstars/net/pace.h"
#include "jstars/gfx/lowlat.h"
#include "jstars/resim/present_gate.h"
#include "jstars/telemetry.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/renderer_vulkan/vk_presenter.h"

extern std::unique_ptr<Vulkan::Presenter> presenter;
extern std::unique_ptr<AmdGpu::Liverpool> liverpool;

namespace Libraries::VideoOut {

constexpr static bool Is32BppPixelFormat(PixelFormat format) {
    switch (format) {
    case PixelFormat::A8R8G8B8Srgb:
    case PixelFormat::A8B8G8R8Srgb:
    case PixelFormat::A2R10G10B10:
    case PixelFormat::A2R10G10B10Srgb:
    case PixelFormat::A2R10G10B10Bt2020Pq:
        return true;
    default:
        return false;
    }
}

constexpr u32 PixelFormatBpp(PixelFormat pixel_format) {
    switch (pixel_format) {
    case PixelFormat::A16R16G16B16Float:
        return 8;
    default:
        return 4;
    }
}

// JStars (jstars/gfx/lowlat.h): a host thread that presents frames early (JSTARS_LOWLAT_EARLY) and/or times each
// frame's GPU work for telemetry. It never touches guest-visible state: flip status, flip/vblank events and display
// buffer labels stay with the present thread at the emulated flip slots.
//
// Ordering: jobs run in post order. Early jobs are posted by the GPU thread under `mutex` together with their flip
// request; with JSTARS_LOWLAT_EARLY on, a request that was not presented early is posted by the present thread at its
// slot, also under `mutex`, so every host present happens in flip order on this one thread.
struct VideoOutDriver::LowLatWorker {
    struct Job {
        Vulkan::Frame* frame = nullptr; // present this frame (null: only time the GPU work)
        VideoOutPort* port = nullptr;
        vk::Semaphore ready{};          // the frame's GPU work, captured at submit (the Frame may be recycled later)
        u64 ready_tick = 0;
        u64 seq = 0;
        bool early = false;
    };

    bool early = false;   // JSTARS_LOWLAT_EARLY
    bool measure = false; // telemetry on: time every frame's GPU work
    std::mutex m;
    std::condition_variable_any cv;
    std::condition_variable_any done_cv;
    std::deque<Job> jobs;
    u64 posted = 0;
    u64 finished = 0;
    std::mutex present_mutex; // early mode: every Presenter present-side call (worker and present thread)
    // Early-present pacing (jstars/gfx/lowlat.h PacedPresentTime). Written by the present thread at each flip slot.
    std::atomic<s64> last_slot_ns{-1}; // steady clock ns of the most recent emulated flip slot
    std::atomic<u64> slot_seq{0};      // the newest flip whose slot has come (its request was taken)
    double vblank_ms = 1000.0 / 60.0;
    double last_present_ms = -1; // worker only: the previous host present
    std::jthread thread;

    static double NowMs() {
        return std::chrono::duration<double, std::milli>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

    /// Early frame: hold it until the paced time, or until its own flip slot comes (never later than stock).
    /// Returns how long it was held (ms).
    double Pace(const Job& job, std::stop_token token) {
        const double ready = NowMs();
        const s64 slot_ns = last_slot_ns.load(std::memory_order_acquire);
        const double period = (job.port->flip_rate + 1) * vblank_ms;
        const double target =
            JStars::LowLat::PacedPresentTime(JStars::LowLat::Get(), ready, last_present_ms,
                                             slot_ns >= 0 ? double(slot_ns) / 1e6 : -1.0, period);
        double now = ready;
        while (now < target && slot_seq.load(std::memory_order_acquire) < job.seq &&
               !token.stop_requested()) {
            // At most 1 ms at a time, so the frame's own slot ends the hold within 1 ms.
            const double left = std::min(target - now, 1.0);
            Common::AccurateSleep(std::chrono::nanoseconds(static_cast<s64>(left * 1e6)), nullptr,
                                  false);
            now = NowMs();
        }
        return now - ready;
    }

    /// Caller holds the driver's `mutex` when the order against other posts matters. Returns the job's ticket.
    u64 Post(const Job& job) {
        u64 ticket;
        {
            std::scoped_lock lk{m};
            jobs.push_back(job);
            ticket = ++posted;
        }
        cv.notify_one();
        return ticket;
    }

    void WaitFor(u64 ticket, std::stop_token token) {
        std::unique_lock lk{m};
        done_cv.wait(lk, token, [&] { return finished >= ticket; });
    }

    void Run(std::stop_token token) {
        Common::SetCurrentThreadName("shadPS4:JStarsPresent");
        Common::SetCurrentThreadPriority(Common::ThreadPriority::High);
        while (true) {
            Job job;
            {
                std::unique_lock lk{m};
                if (!cv.wait(lk, token, [&] { return !jobs.empty(); })) {
                    break;
                }
                job = jobs.front();
                jobs.pop_front();
            }
            if (job.ready) {
                presenter->WaitFrameReady(job.ready, job.ready_tick);
                JStars::Telemetry::OnGpuDone(job.seq);
            }
            if (job.frame != nullptr) {
                const double hold_ms = job.early ? Pace(job, token) : -1.0;
                std::scoped_lock pl{present_mutex};
                presenter->SetHDR(job.port->is_hdr);
                const auto t = std::chrono::steady_clock::now();
                presenter->Present(job.frame);
                const double cpu_ms =
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
                u64 vblank;
                {
                    std::scoped_lock vl{job.port->vo_mutex};
                    vblank = job.port->vblank_status.count;
                }
                last_present_ms = NowMs();
                JStars::Telemetry::OnFramePresented(job.seq, vblank, job.early, cpu_ms, hold_ms);
            }
            {
                std::scoped_lock lk{m};
                ++finished;
            }
            done_cv.notify_all();
        }
        {
            std::scoped_lock lk{m};
            finished = ~u64{0}; // release any waiter
        }
        done_cv.notify_all();
    }
};

VideoOutDriver::VideoOutDriver(u32 width, u32 height) {
    main_port.resolution.full_width = width;
    main_port.resolution.full_height = height;
    main_port.resolution.pane_width = width;
    main_port.resolution.pane_height = height;
    // JStars: the low-latency / stage-timing worker, only when a switch needs it (jstars/gfx/lowlat.h).
    const auto& ll = JStars::LowLat::Get();
    if (ll.early || JStars::Telemetry::Enabled()) {
        lowlat = std::make_unique<LowLatWorker>();
        lowlat->early = ll.early;
        lowlat->measure = JStars::Telemetry::Enabled();
        lowlat->vblank_ms = 1000.0 / double(EmulatorSettings.GetVblankFrequency());
        lowlat->thread = std::jthread([w = lowlat.get()](std::stop_token token) { w->Run(token); });
        LOG_INFO(Lib_VideoOut, "jstars lowlat: {}; present worker on (early present {}, GPU timing {})",
                 JStars::LowLat::Describe(ll), lowlat->early ? "on" : "off", lowlat->measure ? "on" : "off");
    }
    present_thread = std::jthread([&](std::stop_token token) { PresentThread(token); });
}

VideoOutDriver::~VideoOutDriver() {
    // The present thread may wait on the worker: stop it first.
    if (present_thread.joinable()) {
        present_thread.request_stop();
        present_thread.join();
    }
    lowlat.reset();
}

int VideoOutDriver::Open(const ServiceThreadParams* params) {
    if (main_port.is_open) {
        return ORBIS_VIDEO_OUT_ERROR_RESOURCE_BUSY;
    }
    main_port.is_open = true;
    liverpool->SetVoPort(&main_port);
    return 1;
}

void VideoOutDriver::Close(s32 handle) {
    std::scoped_lock lock{mutex};

    // Mark as closed
    main_port.is_open = false;
    main_port.flip_rate = 0;
    main_port.prev_index = -1;

    // Clear port information
    std::memset(main_port.buffer_labels.data(), 0, sizeof(main_port.buffer_labels));
    std::memset(main_port.groups.data(), 0, sizeof(main_port.groups));
    std::memset(&main_port.vblank_status, 0, sizeof(main_port.vblank_status));
    main_port.flip_status = FlipStatus{};

    // Re-initialize buffers
    std::memset(main_port.buffer_slots.data(), 0, sizeof(main_port.buffer_slots));
    for (auto& buffer : main_port.buffer_slots) {
        buffer.group_index = -1;
    }

    // Clear events
    for (auto event : main_port.flip_events) {
        auto equeue = Kernel::GetEqueue(event);
        if (equeue != nullptr) {
            equeue->RemoveEvent(static_cast<u64>(OrbisVideoOutInternalEventId::Flip),
                                Kernel::OrbisKernelEvent::Filter::VideoOut);
        }
    }
    main_port.flip_events.clear();
    for (auto event : main_port.vblank_events) {
        auto equeue = Kernel::GetEqueue(event);
        if (equeue != nullptr) {
            equeue->RemoveEvent(static_cast<u64>(OrbisVideoOutInternalEventId::Vblank),
                                Kernel::OrbisKernelEvent::Filter::VideoOut);
        }
    }
    main_port.vblank_events.clear();
}

VideoOutPort* VideoOutDriver::GetPort(int handle) {
    if (handle != 1) [[unlikely]] {
        return nullptr;
    }
    return &main_port;
}

int VideoOutDriver::RegisterBuffers(VideoOutPort* port, s32 startIndex, void* const* addresses,
                                    s32 bufferNum, const BufferAttribute* attribute) {
    const s32 group_index = port->FindFreeGroup();
    if (group_index >= MaxDisplayBufferGroups) {
        return ORBIS_VIDEO_OUT_ERROR_NO_EMPTY_SLOT;
    }

    if (startIndex + bufferNum > MaxDisplayBuffers || startIndex > MaxDisplayBuffers ||
        bufferNum > MaxDisplayBuffers) {
        LOG_ERROR(Lib_VideoOut,
                  "Attempted to register too many buffers startIndex = {}, bufferNum = {}",
                  startIndex, bufferNum);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }

    const s32 end_index = startIndex + bufferNum;
    if (bufferNum > 0 &&
        std::any_of(port->buffer_slots.begin() + startIndex, port->buffer_slots.begin() + end_index,
                    [](auto& buffer) { return buffer.group_index != -1; })) {
        return ORBIS_VIDEO_OUT_ERROR_SLOT_OCCUPIED;
    }

    if (attribute->reserved0 != 0 || attribute->reserved1 != 0) {
        LOG_ERROR(Lib_VideoOut, "Invalid reserved members");
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }
    if (attribute->aspect_ratio != 0) {
        LOG_ERROR(Lib_VideoOut, "Invalid aspect ratio = {}", attribute->aspect_ratio);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_ASPECT_RATIO;
    }
    if (attribute->width > attribute->pitch_in_pixel) {
        LOG_ERROR(Lib_VideoOut, "Buffer width {} is larger than pitch {}", attribute->width,
                  attribute->pitch_in_pixel);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_PITCH;
    }
    if (attribute->tiling_mode < TilingMode::Tile || attribute->tiling_mode > TilingMode::Linear) {
        LOG_ERROR(Lib_VideoOut, "Invalid tilingMode = {}",
                  static_cast<u32>(attribute->tiling_mode));
        return ORBIS_VIDEO_OUT_ERROR_INVALID_TILING_MODE;
    }

    LOG_INFO(Lib_VideoOut,
             "startIndex = {}, bufferNum = {}, pixelFormat = {}, aspectRatio = {}, "
             "tilingMode = {}, width = {}, height = {}, pitchInPixel = {}, option = {:#x}",
             startIndex, bufferNum, GetPixelFormatString(attribute->pixel_format),
             attribute->aspect_ratio, static_cast<u32>(attribute->tiling_mode), attribute->width,
             attribute->height, attribute->pitch_in_pixel, attribute->option);

    auto& group = port->groups[group_index];
    std::memcpy(&group.attrib, attribute, sizeof(BufferAttribute));
    group.is_occupied = true;

    for (u32 i = 0; i < bufferNum; i++) {
        const uintptr_t address = reinterpret_cast<uintptr_t>(addresses[i]);
        port->buffer_slots[startIndex + i] = VideoOutBuffer{
            .group_index = group_index,
            .address_left = address,
            .address_right = 0,
        };

        // Reset flip label also when registering buffer
        port->buffer_labels[startIndex + i] = 0;
        port->SignalVoLabel();

        presenter->RegisterVideoOutSurface(group, address);
        LOG_INFO(Lib_VideoOut, "buffers[{}] = {:#x}", i + startIndex, address);
    }

    return group_index;
}

int VideoOutDriver::UnregisterBuffers(VideoOutPort* port, s32 attributeIndex) {
    if (attributeIndex >= MaxDisplayBufferGroups || !port->groups[attributeIndex].is_occupied) {
        LOG_ERROR(Lib_VideoOut, "Invalid attribute index {}", attributeIndex);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }

    auto& group = port->groups[attributeIndex];
    group.is_occupied = false;

    for (auto& buffer : port->buffer_slots) {
        if (buffer.group_index != attributeIndex) {
            continue;
        }
        buffer.group_index = -1;
    }

    return ORBIS_OK;
}

int VideoOutDriver::ChangeBufferAttribute(VideoOutPort* port, s32 attributeIndex,
                                          const BufferAttribute* attribute) {
    if (attributeIndex >= MaxDisplayBufferGroups || !port->groups[attributeIndex].is_occupied) {
        LOG_ERROR(Lib_VideoOut, "Invalid attribute index {}", attributeIndex);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }

    if (attribute->reserved0 != 0 || attribute->reserved1 != 0) {
        LOG_ERROR(Lib_VideoOut, "Invalid reserved members");
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }
    if (attribute->aspect_ratio != 0) {
        LOG_ERROR(Lib_VideoOut, "Invalid aspect ratio = {}", attribute->aspect_ratio);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_ASPECT_RATIO;
    }
    if (attribute->width > attribute->pitch_in_pixel) {
        LOG_ERROR(Lib_VideoOut, "Buffer width {} is larger than pitch {}", attribute->width,
                  attribute->pitch_in_pixel);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_PITCH;
    }
    if (attribute->tiling_mode < TilingMode::Tile || attribute->tiling_mode > TilingMode::Linear) {
        LOG_ERROR(Lib_VideoOut, "Invalid tilingMode = {}",
                  static_cast<u32>(attribute->tiling_mode));
        return ORBIS_VIDEO_OUT_ERROR_INVALID_TILING_MODE;
    }

    LOG_INFO(Lib_VideoOut,
             "attributeIndex = {}, pixelFormat = {}, aspectRatio = {}, "
             "tilingMode = {}, width = {}, height = {}, pitchInPixel = {}, option = {:#x}",
             attributeIndex, GetPixelFormatString(attribute->pixel_format), attribute->aspect_ratio,
             static_cast<u32>(attribute->tiling_mode), attribute->width, attribute->height,
             attribute->pitch_in_pixel, attribute->option);

    std::unique_lock lock{port->port_mutex};
    std::memcpy(&port->groups[attributeIndex].attrib, attribute, sizeof(BufferAttribute));
    return 0;
}

double VideoOutDriver::PresentRequest(const Request& req) {
    const auto t = std::chrono::steady_clock::now();
    // Update HDR status before presenting.
    presenter->SetHDR(req.port->is_hdr);

    // Present the frame.
    presenter->Present(req.frame);
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}

void VideoOutDriver::FinishFlip(const Request& req) {
    // Update flip status.
    auto* port = req.port;
    {
        std::unique_lock lock{port->port_mutex};
        auto& flip_status = port->flip_status;
        flip_status.count++;
        flip_status.process_time = Libraries::Kernel::sceKernelGetProcessTime();
        flip_status.tsc = Libraries::Kernel::sceKernelReadTsc();
        flip_status.flip_arg = req.flip_arg;
        flip_status.current_buffer = req.index;
        if (req.eop) {
            --flip_status.gc_queue_num;
        }
        --flip_status.flip_pending_num;
    }

    // Trigger flip events for the port.
    for (auto event : port->flip_events) {
        auto equeue = Kernel::GetEqueue(event);
        if (equeue != nullptr) {
            equeue->TriggerEvent(
                static_cast<u64>(OrbisVideoOutInternalEventId::Flip),
                Kernel::OrbisKernelEvent::Filter::VideoOut,
                reinterpret_cast<void*>(static_cast<u64>(OrbisVideoOutInternalEventId::Flip) |
                                        (req.flip_arg << 16)));
        }
    }

    // Reset prev flip label
    if (port->prev_index != -1) {
        port->buffer_labels[port->prev_index] = 0;
        port->SignalVoLabel();
    }
    // save to prev buf index
    port->prev_index = req.index;
}

void VideoOutDriver::CompleteFlipNow(VideoOutPort* port, s32 index, s64 flip_arg, bool is_eop) {
    {
        std::unique_lock lock{port->port_mutex};
        auto& flip_status = port->flip_status;
        flip_status.count++;
        flip_status.process_time = Libraries::Kernel::sceKernelGetProcessTime();
        flip_status.tsc = Libraries::Kernel::sceKernelReadTsc();
        flip_status.flip_arg = flip_arg;
        flip_status.current_buffer = index;
        if (is_eop) {
            --flip_status.gc_queue_num;
        }
        --flip_status.flip_pending_num;
    }

    for (auto event : port->flip_events) {
        auto equeue = Kernel::GetEqueue(event);
        if (equeue != nullptr) {
            equeue->TriggerEvent(
                static_cast<u64>(OrbisVideoOutInternalEventId::Flip),
                Kernel::OrbisKernelEvent::Filter::VideoOut,
                reinterpret_cast<void*>(static_cast<u64>(OrbisVideoOutInternalEventId::Flip) |
                                        (flip_arg << 16)));
        }
    }

    if (port->prev_index != -1) {
        port->buffer_labels[port->prev_index] = 0;
        port->SignalVoLabel();
    }
    port->prev_index = index;

    // The vblanks this frame stands for (whole flip periods, so the present thread keeps its phase).
    const u64 vblanks = JStars::Resim::PresentGate::VblanksPerFlip(port->flip_rate);
    {
        std::scoped_lock lock{port->vo_mutex};
        auto& vblank_status = port->vblank_status;
        for (u64 i = 0; i < vblanks; ++i) {
            for (auto event : port->vblank_events) {
                auto equeue = Kernel::GetEqueue(event);
                if (equeue != nullptr) {
                    equeue->TriggerEvent(
                        static_cast<u64>(OrbisVideoOutInternalEventId::Vblank),
                        Kernel::OrbisKernelEvent::Filter::VideoOut,
                        reinterpret_cast<void*>(
                            static_cast<u64>(OrbisVideoOutInternalEventId::Vblank) |
                            (vblank_status.count << 16)));
                }
            }
            vblank_status.count++;
        }
        vblank_status.process_time = Libraries::Kernel::sceKernelGetProcessTime();
        vblank_status.tsc = Libraries::Kernel::sceKernelReadTsc();
        port->vblank_cv.notify_all();
    }
    JStars::Resim::PresentGate::Count(JStars::Resim::PresentGate::Event::Flip, vblanks);
}

void VideoOutDriver::DrawBlankFrame() {
    // JStars: with early present the worker presents too; keep present-side presenter calls one at a time.
    std::unique_lock<std::mutex> pl;
    if (lowlat && lowlat->early) {
        pl = std::unique_lock{lowlat->present_mutex};
    }
    const auto empty_frame = presenter->PrepareBlankFrame(true);
    presenter->Present(empty_frame, false, false);
}

void VideoOutDriver::DrawLastFrame() {
    std::unique_lock<std::mutex> pl;
    if (lowlat && lowlat->early) {
        pl = std::unique_lock{lowlat->present_mutex};
    }
    const auto frame = presenter->PrepareLastFrame();
    if (frame != nullptr) {
        presenter->Present(frame, true);
    }
}

bool VideoOutDriver::SubmitFlip(VideoOutPort* port, s32 index, s64 flip_arg,
                                bool is_eop /*= false*/) {
    {
        std::unique_lock lock{port->port_mutex};
        if (index != -1 && port->flip_status.flip_pending_num > 16) {
            LOG_ERROR(Lib_VideoOut, "Flip queue is full");
            return false;
        }

        if (is_eop) {
            ++port->flip_status.gc_queue_num;
        }
        ++port->flip_status.flip_pending_num; // integral GPU and CPU pending flips counter
        port->flip_status.submit_tsc = Libraries::Kernel::sceKernelReadTsc();
    }
    const bool resim = JStars::Resim::PresentGate::Active();
    u64 seq = 0;
    if (!resim) {
        seq = flip_seq.fetch_add(1, std::memory_order_relaxed) + 1;
        JStars::Telemetry::OnFlipSubmitted(seq);
    }
    // Also for a re-run frame: the frame boundary is "first main-thread pad read after a flip".
    JStars::FrameClock::OnFlipSubmit();

    if (resim) {
        CompleteFlipNow(port, index, flip_arg, is_eop);
        return true;
    }

    if (!is_eop) {
        // Non EOP flips can arrive from any thread so ask GPU thread to perform them
        liverpool->SendCommand(
            [=, this]() { SubmitFlipInternal(port, index, flip_arg, is_eop, seq); });
    } else {
        SubmitFlipInternal(port, index, flip_arg, is_eop, seq);
    }

    return true;
}

void VideoOutDriver::SubmitFlipInternal(VideoOutPort* port, s32 index, s64 flip_arg, bool is_eop,
                                        u64 seq) {
    Vulkan::Frame* frame;
    if (index == -1) {
        frame = presenter->PrepareBlankFrame(false);
    } else {
        const auto& buffer = port->buffer_slots[index];
        ASSERT_MSG(buffer.group_index >= 0, "Trying to flip an unregistered buffer!");
        const auto& group = port->groups[buffer.group_index];
        frame = presenter->PrepareFrame(group, buffer.address_left);
    }

    std::scoped_lock lock{mutex};
    // JStars (jstars/gfx/lowlat.h): next in line -> present on the host as soon as its GPU work is done; the guest
    // still sees the flip complete at its slot (PresentThread). Decided under `mutex` with the push, so the worker's
    // job order is the flip order.
    const bool early =
        lowlat && JStars::LowLat::PresentEarly(JStars::LowLat::Get(), index, requests.size(), false);
    requests.push({
        .frame = frame,
        .port = port,
        .flip_arg = flip_arg,
        .index = index,
        .eop = is_eop,
        .seq = seq,
        .early = early,
    });
    if (lowlat && (early || lowlat->measure)) {
        lowlat->Post({
            .frame = early ? frame : nullptr,
            .port = port,
            .ready = frame->ready_semaphore,
            .ready_tick = frame->ready_tick,
            .seq = seq,
            .early = early,
        });
    }
}

void VideoOutDriver::PresentThread(std::stop_token token) {
    const std::chrono::nanoseconds vblank_period(1000000000 /
                                                 EmulatorSettings.GetVblankFrequency());

    Common::SetCurrentThreadName("shadPS4:PresentThread");
    Common::SetCurrentThreadRealtime(vblank_period);

    Common::AccurateTimer timer{vblank_period};

    // JStars: with early present, a request that was not presented early is handed to the worker here, under
    // `mutex`, so it is presented before any later early frame (ticket: wait for it before completing the flip).
    const bool early_mode = lowlat && lowlat->early;
    u64 present_ticket = 0;
    const auto receive_request = [this, early_mode, &present_ticket] -> Request {
        std::scoped_lock lk{mutex};
        if (!requests.empty()) {
            const auto request = requests.front();
            requests.pop();
            if (early_mode && request.early) {
                // Its slot has come: a paced hold (LowLatWorker::Pace) ends now.
                lowlat->slot_seq.store(request.seq, std::memory_order_release);
            }
            if (early_mode && !request.early) {
                present_ticket = lowlat->Post({
                    .frame = request.frame,
                    .port = request.port,
                    .seq = request.seq,
                    .early = false,
                });
            }
            return request;
        }
        return {};
    };

    while (!token.stop_requested()) {
        timer.Start();

        if (DebugState.IsGuestThreadsPaused()) {
            DrawLastFrame();
            timer.End();
            continue;
        }

        // Check if it's time to take a request.
        auto& vblank_status = main_port.vblank_status;
        if (vblank_status.count % (main_port.flip_rate + 1) == 0) {
            if (early_mode) {
                lowlat->last_slot_ns.store(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                               std::chrono::steady_clock::now().time_since_epoch())
                                               .count(),
                                           std::memory_order_release);
            }
            const auto request = receive_request();
            if (!request) {
                if (main_port.is_open) {
                    JStars::Telemetry::OnMissedSlot();
                }
                if (timer.GetTotalWait().count() < 0) { // Dont draw too fast
                    if (!main_port.is_open) {
                        DrawBlankFrame();
                    } else if (ImGui::Core::MustKeepDrawing()) {
                        DrawLastFrame();
                    }
                }
            } else if (early_mode) {
                // JStars: the worker presents (already did, for an early frame); the guest sees the flip now, at
                // the same emulated slot as stock.
                if (!request.early) {
                    lowlat->WaitFor(present_ticket, token);
                }
                FinishFlip(request);
                JStars::Telemetry::OnFlipSlot(request.seq);
                FRAME_END;
            } else {
                const double present_cpu_ms = PresentRequest(request);
                JStars::Telemetry::OnFramePresented(request.seq, vblank_status.count, false,
                                                    present_cpu_ms);
                FinishFlip(request);
                JStars::Telemetry::OnFlipSlot(request.seq);
                FRAME_END;
            }
        }

        {
            // Needs lock here as can be concurrently read by `sceVideoOutGetVblankStatus`
            std::scoped_lock lock{main_port.vo_mutex};

            // Trigger flip events for the port
            for (auto event : main_port.vblank_events) {
                auto equeue = Kernel::GetEqueue(event);
                if (equeue != nullptr) {
                    equeue->TriggerEvent(
                        static_cast<u64>(OrbisVideoOutInternalEventId::Vblank),
                        Kernel::OrbisKernelEvent::Filter::VideoOut,
                        reinterpret_cast<void*>(
                            static_cast<u64>(OrbisVideoOutInternalEventId::Vblank) |
                            (vblank_status.count << 16)));
                }
            }

            // Update vblank status
            vblank_status.count++;
            vblank_status.process_time = Libraries::Kernel::sceKernelGetProcessTime();
            vblank_status.tsc = Libraries::Kernel::sceKernelReadTsc();
            main_port.vblank_cv.notify_all();
        }

        timer.End();
        // Netplay time sync (pace.h): the PC that runs ahead gets slightly longer vblanks. 0 offline.
        if (const s64 adj = JStars::Net::Pace::Global().VblankAdjustNs(vblank_period.count());
            adj != 0) {
            timer.AddWait(std::chrono::nanoseconds(adj));
        }
    }
}

} // namespace Libraries::VideoOut
