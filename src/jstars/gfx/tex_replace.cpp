// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "common/logging/log.h"
#include "common/thread.h"
#include "jstars/mode/mode.h"
#include "jstars/gfx/dds.h"
#include "jstars/gfx/tex_budget.h"
#include "jstars/gfx/tex_formats.h"
#include "jstars/gfx/tex_key.h"
#include "jstars/gfx/tex_pack.h"
#include "jstars/gfx/tex_replace.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/image.h"
#include "video_core/texture_cache/image_view.h"

#include <vk_mem_alloc.h>

namespace JStars::Gfx {

static_assert(VkFmt::R5G6B5 == VK_FORMAT_R5G6B5_UNORM_PACK16 && VkFmt::A1R5G5B5 == VK_FORMAT_A1R5G5B5_UNORM_PACK16 &&
              VkFmt::R8 == VK_FORMAT_R8_UNORM && VkFmt::R8G8 == VK_FORMAT_R8G8_UNORM &&
              VkFmt::Rgba8 == VK_FORMAT_R8G8B8A8_UNORM && VkFmt::Rgba8Srgb == VK_FORMAT_R8G8B8A8_SRGB &&
              VkFmt::Bgra8 == VK_FORMAT_B8G8R8A8_UNORM && VkFmt::Bgra8Srgb == VK_FORMAT_B8G8R8A8_SRGB &&
              VkFmt::A2B10G10R10 == VK_FORMAT_A2B10G10R10_UNORM_PACK32 &&
              VkFmt::Bc1Rgb == VK_FORMAT_BC1_RGB_UNORM_BLOCK && VkFmt::Bc1 == VK_FORMAT_BC1_RGBA_UNORM_BLOCK &&
              VkFmt::Bc1Srgb == VK_FORMAT_BC1_RGBA_SRGB_BLOCK && VkFmt::Bc2 == VK_FORMAT_BC2_UNORM_BLOCK &&
              VkFmt::Bc3 == VK_FORMAT_BC3_UNORM_BLOCK && VkFmt::Bc3Srgb == VK_FORMAT_BC3_SRGB_BLOCK &&
              VkFmt::Bc4 == VK_FORMAT_BC4_UNORM_BLOCK && VkFmt::Bc5 == VK_FORMAT_BC5_UNORM_BLOCK &&
              VkFmt::Bc7 == VK_FORMAT_BC7_UNORM_BLOCK && VkFmt::Bc7Srgb == VK_FORMAT_BC7_SRGB_BLOCK,
              "format table out of step with vulkan_core.h");

namespace {

using VideoCore::ImageFlagBits;

constexpr u32 kMaxHashedUploads = 16;          // a texture re-uploaded more often is dynamic; stop keying it
constexpr u64 kMaxKeyedGuestBytes = 64ull << 20;
constexpr u64 kUploadBytesPerWindow = 8ull << 20; // staging copies per 16 ms window (GPU thread memcpy)
constexpr u64 kMinIdleTicks = 64;              // ticks an entry must sit unused before it may be evicted
constexpr u64 kRetryTicks = 600;               // budget-blocked entries are retried after this many ticks
constexpr u64 kMaxFileBytes = 512ull << 20;
constexpr u64 kMaxDumpCount = 100000;
constexpr u64 kMaxDumpBytes = 16ull << 30;

std::string Env(const char* name) {
    const char* v = std::getenv(name);
    return v ? std::string(v) : std::string();
}

u64 EnvNum(const char* name, u64 fallback) {
    const std::string v = Env(name);
    if (v.empty()) {
        return fallback;
    }
    char* end = nullptr;
    const unsigned long long n = std::strtoull(v.c_str(), &end, 10);
    return (end && *end == '\0') ? n : fallback;
}

// The pack is an Enhanced-mode feature; the dump is a test tool and works in both modes.
std::string PackDir() {
    return JStars::Mode::Allows(JStars::Mode::Feature::HdTextures) ? Env("JSTARS_TEX_PACK")
                                                                    : std::string{};
}

bool ReadActive() {
    return !Env("JSTARS_TEX_DUMP").empty() || !PackDir().empty();
}

struct LoadRequest {
    u64 key;
    std::string file;
    OrigTex orig;
};

struct LoadResult {
    u64 key = 0;
    bool ok = false;
    std::string reason;
    DdsInfo info;
    std::vector<u8> bytes;
};

struct DumpJob {
    u64 key = 0;
    std::vector<u8> header;
    std::vector<u8> payload;
    std::string json;
};

struct ViewSlot {
    vk::Format format;
    vk::ImageViewType type;
    vk::ComponentMapping mapping;
    vk::ImageView view;
};

struct Entry {
    enum class State : u8 { Pending, Ready, Failed, Waiting };
    State state = State::Pending;
    Family family = Family::None;
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation alloc = VK_NULL_HANDLE;
    u32 mips = 1;
    u64 retry_tick = 0;
    std::vector<ViewSlot> views;
};

struct Stats {
    u64 keyed = 0, dump_queued = 0, dump_written = 0, dump_bytes = 0, loads = 0, load_failures = 0, uploaded = 0,
        upload_bytes = 0, evicted = 0, budget_waits = 0, binds = 0;
    bool operator==(const Stats&) const = default;
};

class Service {
public:
    Service()
        : dump_dir{Env("JSTARS_TEX_DUMP")}, pack_dir{PackDir()},
          budget{EnvNum("JSTARS_TEX_BUDGET_MB", 300) << 20},
          dump_min{static_cast<u32>(EnvNum("JSTARS_TEX_DUMP_MIN", 8))} {
        if (!dump_dir.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(dump_dir, ec);
            LOG_INFO(Render_Vulkan, "jstars hdtex: dumping textures to {}", dump_dir);
            std::thread([this] { DumpMain(); }).detach();
        }
        if (!pack_dir.empty()) {
            LOG_INFO(Render_Vulkan, "jstars hdtex: replacement pack {}, budget {} MB", pack_dir,
                     budget.Limit() >> 20);
            std::thread([this] { LoadMain(); }).detach();
        }
    }

    bool Dumping() const {
        return !dump_dir.empty();
    }
    bool Packing() const {
        return !pack_dir.empty();
    }

    void OnUploaded(VideoCore::Image& image, u64 data_hash, Vulkan::Runtime& runtime, Vulkan::Scheduler& scheduler);
    vk::ImageView Find(const VideoCore::Image& image, const VideoCore::ImageViewInfo& view, Vulkan::Runtime& runtime,
                       Vulkan::Scheduler& scheduler);

private:
    // --- render thread side (under mutex)
    void RequestLocked(u64 key, const OrigTex& orig, u64 tick);
    void PumpLocked(Vulkan::Runtime& runtime, Vulkan::Scheduler& scheduler);
    bool UploadLocked(LoadResult& r, Vulkan::Runtime& runtime, Vulkan::Scheduler& scheduler);
    void DestroyLocked(Entry& e, vk::Device device, VmaAllocator allocator);
    vk::ImageView ViewLocked(Entry& e, const VideoCore::ImageViewInfo& view, const Vulkan::Instance& instance);
    void MaybeDumpLocked(VideoCore::Image& image, u64 key, const TexDesc& desc, Vulkan::Runtime& runtime,
                         Vulkan::Scheduler& scheduler);
    void LogStatsLocked(bool force);

    // --- worker threads
    void LoadMain();
    void DumpMain();

    const std::string dump_dir;
    const std::string pack_dir;

    std::mutex mutex;
    Budget budget;
    const u32 dump_min;
    std::unordered_map<u64, Entry> entries;
    std::unordered_set<u64> dumped;
    std::deque<LoadResult> ready; // loaded, waiting for upload budget this tick
    std::unordered_map<u32, bool> format_ok;
    std::chrono::steady_clock::time_point window_start{};
    u64 window_upload_bytes = 0;
    u64 dump_bytes_queued = 0;
    Stats stats;
    Stats stats_logged;
    std::chrono::steady_clock::time_point last_log{};

    // Pack index: written once by the loader before index_ready, read-only afterwards.
    PackIndex index;
    std::atomic<bool> index_ready{false};

    // Loader queue.
    std::mutex load_mutex;
    std::condition_variable load_cv;
    std::deque<LoadRequest> load_queue;
    std::deque<LoadResult> load_done;
    std::atomic<u32> load_done_count{0};

    // Dump queue.
    std::mutex dump_mutex;
    std::condition_variable dump_cv;
    std::deque<DumpJob> dump_queue;
    std::atomic<u64> dump_written{0};
    std::atomic<u64> dump_written_bytes{0};
};

Service& Get() {
    // Never destroyed: worker threads are detached and Vulkan objects must not be freed after the device is gone.
    static Service* service = new Service();
    return *service;
}

TexDesc DescOf(const VideoCore::Image& image) {
    const auto& i = image.info;
    TexDesc d;
    d.vk_format = static_cast<u32>(i.pixel_format);
    d.width = i.size.width;
    d.height = i.size.height;
    d.depth = i.size.depth;
    d.levels = i.resources.levels;
    d.layers = i.resources.layers;
    d.type = static_cast<u32>(i.type);
    d.tile_mode = static_cast<u32>(i.tile_mode);
    d.pitch = i.pitch;
    d.num_bits = i.num_bits;
    d.guest_size = i.guest_size;
    return d;
}

// ---------------------------------------------------------------- workers

void Service::LoadMain() {
    Common::SetCurrentThreadName("JStars:TexPack");
    namespace fs = std::filesystem;
    const fs::path root{pack_dir};
    std::error_code ec;
    const fs::path tsv = root / "index.tsv";
    if (fs::is_regular_file(tsv, ec)) {
        std::ifstream f(tsv, std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        std::vector<std::string> errors;
        index.LoadTsv(text, &errors);
        for (std::size_t i = 0; i < errors.size() && i < 8; ++i) {
            LOG_WARNING(Render_Vulkan, "jstars hdtex: {}", errors[i]);
        }
    } else {
        for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
            if (it->is_regular_file(ec)) {
                index.AddFile(it->path().filename().string());
            }
        }
    }
    LOG_INFO(Render_Vulkan, "jstars hdtex: pack index ready, {} replacements ({} MB listed)", index.Size(),
             index.KnownBytes() >> 20);
    index_ready.store(true, std::memory_order_release);

    for (;;) {
        LoadRequest req;
        {
            std::unique_lock lk{load_mutex};
            load_cv.wait(lk, [this] { return !load_queue.empty(); });
            req = std::move(load_queue.front());
            load_queue.pop_front();
        }
        LoadResult r;
        r.key = req.key;
        const fs::path path = root / fs::path(req.file);
        std::ifstream f(path, std::ios::binary | std::ios::ate);
        const auto size = f ? static_cast<u64>(f.tellg()) : 0;
        if (!f || size == 0 || size > kMaxFileBytes) {
            r.reason = "cannot read file";
        } else {
            r.bytes.resize(static_cast<std::size_t>(size));
            f.seekg(0);
            f.read(reinterpret_cast<char*>(r.bytes.data()), static_cast<std::streamsize>(size));
            std::string err;
            if (!f) {
                r.reason = "short read";
            } else if (!ParseDds(r.bytes.data(), r.bytes.size(), r.info, &err)) {
                r.reason = err;
            } else {
                const Fit fit = CheckFit(req.orig, r.info);
                r.ok = fit.ok;
                r.reason = fit.reason;
            }
        }
        if (!r.ok) {
            r.bytes.clear();
            r.bytes.shrink_to_fit();
        }
        {
            std::scoped_lock lk{load_mutex};
            load_done.push_back(std::move(r));
        }
        load_done_count.fetch_add(1, std::memory_order_release);
    }
}

void Service::DumpMain() {
    Common::SetCurrentThreadName("JStars:TexDump");
    namespace fs = std::filesystem;
    const fs::path root{dump_dir};
    for (;;) {
        DumpJob job;
        {
            std::unique_lock lk{dump_mutex};
            dump_cv.wait(lk, [this] { return !dump_queue.empty(); });
            job = std::move(dump_queue.front());
            dump_queue.pop_front();
        }
        const std::string stem = KeyHex(job.key);
        const fs::path tmp = root / (stem + ".dds.part");
        {
            std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
            f.write(reinterpret_cast<const char*>(job.header.data()),
                    static_cast<std::streamsize>(job.header.size()));
            f.write(reinterpret_cast<const char*>(job.payload.data()),
                    static_cast<std::streamsize>(job.payload.size()));
            if (!f) {
                LOG_WARNING(Render_Vulkan, "jstars hdtex: cannot write dump {}", tmp.string());
                continue;
            }
        }
        std::error_code ec;
        fs::rename(tmp, root / (stem + ".dds"), ec);
        std::ofstream(root / (stem + ".json"), std::ios::binary | std::ios::trunc) << job.json;
        dump_written.fetch_add(1, std::memory_order_relaxed);
        dump_written_bytes.fetch_add(job.payload.size(), std::memory_order_relaxed);
    }
}

// ---------------------------------------------------------------- render thread

void Service::OnUploaded(VideoCore::Image& image, u64 data_hash, Vulkan::Runtime& runtime,
                         Vulkan::Scheduler& scheduler) {
    const TexDesc desc = DescOf(image);
    const u64 key = MakeKey(data_hash, desc);
    image.jstars_tex_key = key;

    std::scoped_lock lk{mutex};
    ++stats.keyed;
    if (Dumping()) {
        MaybeDumpLocked(image, key, desc, runtime, scheduler);
    }
    if (Packing() && index_ready.load(std::memory_order_acquire) && !entries.count(key)) {
        // Ask early so the replacement is often resident by the first draw that samples it.
        if (const FormatInfo* f = FromVk(desc.vk_format)) {
            RequestLocked(key, OrigTex{desc.width, desc.height, desc.levels, f->family}, scheduler.CurrentTick());
        }
    }
    LogStatsLocked(false);
}

void Service::MaybeDumpLocked(VideoCore::Image& image, u64 key, const TexDesc& desc, Vulkan::Runtime& runtime,
                              Vulkan::Scheduler& scheduler) {
    if (dumped.count(key) || stats.dump_queued >= kMaxDumpCount || dump_bytes_queued >= kMaxDumpBytes) {
        return;
    }
    if (desc.width < dump_min || desc.height < dump_min || image.info.props.is_volume || !image.backing) {
        return;
    }
    const auto& ci = image.backing->image.image_ci;
    const FormatInfo* f = FromVk(static_cast<u32>(ci.format));
    if (!f || ci.imageType != vk::ImageType::e2D || ci.samples != vk::SampleCountFlagBits::e1) {
        return;
    }
    dumped.insert(key);

    const u32 levels = ci.mipLevels;
    const u32 layers = ci.arrayLayers;
    std::vector<u64> mip_bytes;
    u64 total = 0;
    for (u32 m = 0; m < levels; ++m) {
        mip_bytes.push_back(MipBytes(*f, std::max(ci.extent.width >> m, 1u), std::max(ci.extent.height >> m, 1u)));
        total += mip_bytes.back() * layers;
    }
    auto staging = runtime.GetStagingPool().Request(total, VideoCore::MemoryType::HostCached, 16, true);
    if (!staging.mapped) {
        runtime.GetStagingPool().FreeDeferred(staging);
        return;
    }
    std::vector<vk::BufferImageCopy> copies;
    u64 offset = staging.offset;
    for (u32 m = 0; m < levels; ++m) {
        copies.push_back(vk::BufferImageCopy{
            .bufferOffset = offset,
            .bufferRowLength = 0,
            .bufferImageHeight = 0,
            .imageSubresource{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .mipLevel = m,
                .baseArrayLayer = 0,
                .layerCount = layers,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {std::max(ci.extent.width >> m, 1u), std::max(ci.extent.height >> m, 1u), 1},
        });
        offset += mip_bytes[m] * layers;
    }
    runtime.DownloadImage(&image, staging.buffer, copies);

    const bool cube = image.info.type == AmdGpu::ImageType::Cube && layers % 6 == 0;
    DumpMeta meta;
    meta.key = key;
    meta.desc = desc;
    meta.backing_vk_format = static_cast<u32>(ci.format);
    meta.dxgi = f->dxgi;
    meta.srgb = f->srgb;
    meta.cube = cube;
    meta.bytes = total;
    meta.first_tick = scheduler.CurrentTick();
    ++stats.dump_queued;
    dump_bytes_queued += total;

    scheduler.DeferOperation([this, &runtime, staging, total, mip_bytes = std::move(mip_bytes), layers, levels, cube,
                              meta, width = ci.extent.width, height = ci.extent.height, dxgi = f->dxgi] {
        staging.Invalidate();
        DumpJob job;
        job.key = meta.key;
        job.header = MakeDdsHeader(dxgi, width, height, levels, layers, cube);
        job.payload = layers > 1
                          ? MipMajorToLayerMajor(staging.mapped, static_cast<std::size_t>(total), mip_bytes, layers)
                          : std::vector<u8>(staging.mapped, staging.mapped + total);
        job.json = DumpJson(meta);
        runtime.GetStagingPool().FreeDeferred(staging);
        {
            std::scoped_lock lk{dump_mutex};
            dump_queue.push_back(std::move(job));
        }
        dump_cv.notify_one();
    });
}

void Service::RequestLocked(u64 key, const OrigTex& orig, u64 tick) {
    const PackEntry* pe = index.Find(key);
    if (!pe) {
        return;
    }
    auto& e = entries[key];
    e.state = Entry::State::Pending;
    e.retry_tick = tick + kRetryTicks;
    {
        std::scoped_lock lk{load_mutex};
        load_queue.push_back(LoadRequest{key, pe->file, orig});
    }
    load_cv.notify_one();
}

vk::ImageView Service::Find(const VideoCore::Image& image, const VideoCore::ImageViewInfo& view,
                            Vulkan::Runtime& runtime, Vulkan::Scheduler& scheduler) {
    const u64 key = image.jstars_tex_key;
    if (key == 0 || !Packing() || !index_ready.load(std::memory_order_acquire)) {
        return {};
    }
    // The index is read-only once ready: textures without a replacement leave here without taking the lock.
    if (!index.Find(key)) {
        return {};
    }
    // Only plain sampled colour art: never anything the GPU wrote, targets, storage or depth.
    if (True(image.flags & ImageFlagBits::GpuModified) || image.usage.render_target || image.usage.depth_target ||
        image.usage.storage || image.info.props.is_depth || image.info.num_samples != 1) {
        return {};
    }
    if (view.is_storage || view.min_lod != 0 || view.range.base.level != 0 || view.range.base.layer != 0 ||
        view.range.extent.layers != 1 || image.info.resources.layers != 1 ||
        view.range.extent.levels != image.info.resources.levels) {
        return {};
    }
    if (view.type != AmdGpu::ImageType::Color2D && view.type != AmdGpu::ImageType::Color2DArray) {
        return {};
    }
    const FormatInfo* fi = FromVk(static_cast<u32>(image.info.pixel_format));
    const FormatInfo* fv = FromVk(static_cast<u32>(view.format));
    if (!fi || !fv || fi->family != fv->family || !IsReplaceableSource(fi->family)) {
        return {};
    }

    std::scoped_lock lk{mutex};
    const u64 tick = scheduler.CurrentTick();
    PumpLocked(runtime, scheduler);
    const auto it = entries.find(key);
    if (it == entries.end()) {
        RequestLocked(key, OrigTex{image.info.size.width, image.info.size.height, image.info.resources.levels,
                                   fi->family},
                      tick);
        return {};
    }
    Entry& e = it->second;
    if (e.state == Entry::State::Waiting && tick >= e.retry_tick) {
        RequestLocked(key, OrigTex{image.info.size.width, image.info.size.height, image.info.resources.levels,
                                   fi->family},
                      tick);
        return {};
    }
    if (e.state != Entry::State::Ready) {
        return {};
    }
    const vk::ImageView v = ViewLocked(e, view, runtime.GetInstance());
    if (v) {
        budget.Touch(key, tick);
        ++stats.binds;
    }
    return v;
}

vk::ImageView Service::ViewLocked(Entry& e, const VideoCore::ImageViewInfo& view, const Vulkan::Instance& instance) {
    const FormatInfo* fv = FromVk(static_cast<u32>(view.format));
    const vk::Format format = static_cast<vk::Format>(ReplacementVk(e.family, fv && fv->srgb));
    const vk::ImageViewType type =
        view.type == AmdGpu::ImageType::Color2DArray ? vk::ImageViewType::e2DArray : vk::ImageViewType::e2D;
    const vk::ComponentMapping mapping = view.mapping == AmdGpu::IdentityMapping
                                             ? vk::ComponentMapping{}
                                             : Vulkan::LiverpoolToVK::ComponentMapping(view.mapping);
    for (const auto& s : e.views) {
        if (s.format == format && s.type == type && s.mapping == mapping) {
            return s.view;
        }
    }
    const vk::ImageViewCreateInfo ci{
        .image = vk::Image{e.image},
        .viewType = type,
        .format = format,
        .components = mapping,
        .subresourceRange{
            .aspectMask = vk::ImageAspectFlagBits::eColor,
            .baseMipLevel = 0,
            .levelCount = e.mips,
            .baseArrayLayer = 0,
            .layerCount = 1,
        },
    };
    const auto [result, v] = instance.GetDevice().createImageView(ci);
    if (result != vk::Result::eSuccess) {
        LOG_WARNING(Render_Vulkan, "jstars hdtex: image view failed: {}", vk::to_string(result));
        return {};
    }
    e.views.push_back(ViewSlot{format, type, mapping, v});
    return v;
}

void Service::PumpLocked(Vulkan::Runtime& runtime, Vulkan::Scheduler& scheduler) {
    const auto now = std::chrono::steady_clock::now();
    if (now - window_start >= std::chrono::milliseconds(16)) {
        window_start = now;
        window_upload_bytes = 0;
    }
    if (load_done_count.load(std::memory_order_acquire) != 0) {
        std::scoped_lock lk{load_mutex};
        while (!load_done.empty()) {
            ready.push_back(std::move(load_done.front()));
            load_done.pop_front();
        }
        load_done_count.store(0, std::memory_order_relaxed);
    }
    while (!ready.empty() && window_upload_bytes < kUploadBytesPerWindow) {
        LoadResult r = std::move(ready.front());
        ready.pop_front();
        ++stats.loads;
        const auto it = entries.find(r.key);
        if (it == entries.end() || it->second.state != Entry::State::Pending) {
            continue;
        }
        if (!r.ok) {
            it->second.state = Entry::State::Failed;
            ++stats.load_failures;
            LOG_WARNING(Render_Vulkan, "jstars hdtex: replacement {} rejected: {}", KeyHex(r.key), r.reason);
            continue;
        }
        window_upload_bytes += r.info.data_bytes;
        UploadLocked(r, runtime, scheduler);
    }
    LogStatsLocked(false);
}

bool Service::UploadLocked(LoadResult& r, Vulkan::Runtime& runtime, Vulkan::Scheduler& scheduler) {
    Entry& e = entries[r.key];
    const auto& instance = runtime.GetInstance();
    const vk::Device device = instance.GetDevice();
    const VmaAllocator allocator = instance.GetAllocator();
    const FormatInfo* f = FromDxgi(r.info.dxgi);
    const u32 vk_format = f ? ReplacementVk(f->family, false) : 0;
    if (!vk_format) {
        e.state = Entry::State::Failed;
        return false;
    }

    // The device must sample the format (and its sRGB twin, chosen per view).
    const auto [ok_it, inserted] = format_ok.try_emplace(vk_format, false);
    if (inserted) {
        const auto needed = vk::FormatFeatureFlagBits::eSampledImage | vk::FormatFeatureFlagBits::eTransferDst;
        const auto unorm = instance.GetPhysicalDevice().getFormatProperties(static_cast<vk::Format>(vk_format));
        const auto srgb = instance.GetPhysicalDevice().getFormatProperties(
            static_cast<vk::Format>(ReplacementVk(f->family, true)));
        ok_it->second = (unorm.optimalTilingFeatures & needed) == needed &&
                        (srgb.optimalTilingFeatures & vk::FormatFeatureFlagBits::eSampledImage);
    }
    if (!ok_it->second) {
        e.state = Entry::State::Failed;
        LOG_WARNING(Render_Vulkan, "jstars hdtex: device cannot sample replacement format {}", vk_format);
        return false;
    }

    // Budget: make room by evicting cold entries the GPU is done with; otherwise wait and retry later.
    const u64 need = r.info.data_bytes;
    if (!budget.Fits(need)) {
        const auto victims = budget.PickVictims(need, scheduler.CurrentTick(), kMinIdleTicks,
                                                [&scheduler](u64 t) { return scheduler.IsFree(t); });
        for (const u64 v : victims) {
            if (const auto vit = entries.find(v); vit != entries.end()) {
                DestroyLocked(vit->second, device, allocator);
                entries.erase(vit);
            }
            budget.Remove(v);
            ++stats.evicted;
        }
        if (!budget.Fits(need)) {
            e.state = Entry::State::Waiting;
            e.retry_tick = scheduler.CurrentTick() + kRetryTicks;
            ++stats.budget_waits;
            return false;
        }
    }

    const vk::ImageCreateInfo image_ci{
        .flags = vk::ImageCreateFlagBits::eMutableFormat,
        .imageType = vk::ImageType::e2D,
        .format = static_cast<vk::Format>(vk_format),
        .extent = {r.info.width, r.info.height, 1},
        .mipLevels = r.info.mips,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
        .sharingMode = vk::SharingMode::eExclusive,
        .initialLayout = vk::ImageLayout::eUndefined,
    };
    const VkImageCreateInfo raw_ci = static_cast<VkImageCreateInfo>(image_ci);
    VmaAllocationCreateInfo alloc_ci{};
    alloc_ci.flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT;
    alloc_ci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    VmaAllocationInfo alloc_info{};
    if (vmaCreateImage(allocator, &raw_ci, &alloc_ci, &e.image, &e.alloc, &alloc_info) != VK_SUCCESS) {
        // Out of VRAM is not an error for the game: keep the original texture.
        e.image = VK_NULL_HANDLE;
        e.alloc = VK_NULL_HANDLE;
        e.state = Entry::State::Waiting;
        e.retry_tick = scheduler.CurrentTick() + kRetryTicks;
        ++stats.budget_waits;
        return false;
    }
    e.family = f->family;
    e.mips = r.info.mips;

    auto staging = runtime.GetStagingPool().Request(r.info.data_bytes, VideoCore::MemoryType::HostUncached, 16);
    if (!staging.mapped) {
        DestroyLocked(e, device, allocator);
        e.state = Entry::State::Failed;
        return false;
    }
    // Only array element 0 exists (CheckFit), so the DDS payload is the mip chain in order.
    std::memcpy(staging.mapped, r.bytes.data() + r.info.data_offset, static_cast<std::size_t>(r.info.data_bytes));
    staging.Flush();

    std::vector<vk::BufferImageCopy> copies;
    u64 offset = staging.offset;
    for (u32 m = 0; m < r.info.mips; ++m) {
        const u32 w = std::max(r.info.width >> m, 1u);
        const u32 h = std::max(r.info.height >> m, 1u);
        copies.push_back(vk::BufferImageCopy{
            .bufferOffset = offset,
            .bufferRowLength = 0,
            .bufferImageHeight = 0,
            .imageSubresource{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .mipLevel = m,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {w, h, 1},
        });
        offset += MipBytes(*f, w, h);
    }

    const vk::ImageSubresourceRange range{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .baseMipLevel = 0,
        .levelCount = r.info.mips,
        .baseArrayLayer = 0,
        .layerCount = 1,
    };
    // The upload command buffer is submitted ahead of the frame's commands, so no render pass is interrupted.
    const vk::CommandBuffer cmd = scheduler.UploadCommandBuffer();
    const vk::ImageMemoryBarrier2 to_dst{
        .srcStageMask = vk::PipelineStageFlagBits2::eNone,
        .srcAccessMask = vk::AccessFlagBits2::eNone,
        .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
        .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eTransferDstOptimal,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = vk::Image{e.image},
        .subresourceRange = range,
    };
    cmd.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_dst});
    cmd.copyBufferToImage(staging.buffer->Handle(), vk::Image{e.image}, vk::ImageLayout::eTransferDstOptimal,
                          copies);
    const vk::ImageMemoryBarrier2 to_read{
        .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
        .oldLayout = vk::ImageLayout::eTransferDstOptimal,
        .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = vk::Image{e.image},
        .subresourceRange = range,
    };
    cmd.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_read});

    budget.Add(r.key, std::max<u64>(alloc_info.size, need), scheduler.CurrentTick());
    e.state = Entry::State::Ready;
    ++stats.uploaded;
    stats.upload_bytes += r.info.data_bytes;
    return true;
}

void Service::DestroyLocked(Entry& e, vk::Device device, VmaAllocator allocator) {
    for (auto& s : e.views) {
        device.destroyImageView(s.view);
    }
    e.views.clear();
    if (e.image) {
        vmaDestroyImage(allocator, e.image, e.alloc);
        e.image = VK_NULL_HANDLE;
        e.alloc = VK_NULL_HANDLE;
    }
}

void Service::LogStatsLocked(bool force) {
    const auto now = std::chrono::steady_clock::now();
    if (!force && now - last_log < std::chrono::seconds(5)) {
        return;
    }
    stats.dump_written = dump_written.load(std::memory_order_relaxed);
    stats.dump_bytes = dump_written_bytes.load(std::memory_order_relaxed);
    if (!force && stats == stats_logged) {
        return;
    }
    last_log = now;
    stats_logged = stats;
    LOG_INFO(Render_Vulkan,
             "jstars hdtex: keyed {} | dump queued {} written {} ({} MB) | pack {} loads {} failed {} uploaded {} "
             "({} MB) binds {} | resident {} ({} MB, peak {} MB of {} MB) evicted {} waits {}",
             stats.keyed, stats.dump_queued, stats.dump_written, stats.dump_bytes >> 20,
             index_ready.load(std::memory_order_acquire) ? index.Size() : 0, stats.loads,
             stats.load_failures, stats.uploaded, stats.upload_bytes >> 20, stats.binds, budget.Count(),
             budget.Used() >> 20, budget.Peak() >> 20, budget.Limit() >> 20, stats.evicted, stats.budget_waits);
}

} // namespace

extern const bool g_tex_hooks = ReadActive();

bool BeginUpload(VideoCore::Image& image) {
    const auto& i = image.info;
    const bool eligible = False(image.flags & ImageFlagBits::GpuDirty) &&
                          False(image.flags & ImageFlagBits::GpuModified) && !image.usage.render_target &&
                          !image.usage.depth_target && !image.usage.storage && !i.props.is_depth &&
                          i.num_samples == 1 && i.guest_address != 0 && i.guest_size != 0 &&
                          i.guest_size <= kMaxKeyedGuestBytes && FromVk(static_cast<u32>(i.pixel_format)) != nullptr &&
                          image.jstars_tex_uploads < kMaxHashedUploads;
    image.jstars_tex_key = 0;
    if (!eligible) {
        return false;
    }
    ++image.jstars_tex_uploads;
    return true;
}

void EndUpload(VideoCore::Image& image, u64 data_hash, Vulkan::Runtime& runtime, Vulkan::Scheduler& scheduler) {
    Get().OnUploaded(image, data_hash, runtime, scheduler);
}

vk::ImageView FindReplacement(const VideoCore::Image& image, const VideoCore::ImageViewInfo& view,
                              Vulkan::Runtime& runtime, Vulkan::Scheduler& scheduler) {
    if (image.jstars_tex_key == 0) {
        return {};
    }
    return Get().Find(image, view, runtime, scheduler);
}

} // namespace JStars::Gfx
