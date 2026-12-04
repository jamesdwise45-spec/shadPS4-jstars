// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// Emulator glue for extra_fighters.h: the setting, the pack folder, the code patches and the
// availability hook's log line.

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>

#include <fmt/format.h>

#include "common/arch.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "common/types.h"
#include "core/file_sys/fs.h"
#include "jstars/extra_fighters/extra_fighters.h"
#include "jstars/mode/mode.h"

namespace JStars::ExtraFighters {

namespace {

std::mutex g_mutex;
State g_state;
std::atomic<bool> g_logged_read{false};

std::optional<std::string> ReadText(const std::filesystem::path& p) {
    std::ifstream in{p, std::ios::binary};
    if (!in) {
        return std::nullopt;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

const char* SourceText(Source s) {
    switch (s) {
    case Source::Env:
        return "JSTARS_EXTRA_FIGHTERS";
    case Source::LauncherFile:
        return "launcher.json";
    default:
        return "default";
    }
}

#if defined(ARCH_X86_64) || defined(_M_X64) || defined(__x86_64__)
// Reached from the reader stub only for the added unit (the stub keeps every other unit on the
// game's own code). Memory only: answers "available" and never writes the save's mask.
PS4_SYSV_ABI u32 UnitAvailableHook(u64 save, s32 unit) {
    if (!g_logged_read.exchange(true)) {
        u32 mask0 = 0;
        if (save != 0) {
            std::memcpy(&mask0, reinterpret_cast<const void*>(save + kMaskOffset), 4);
        }
        LOG_INFO(Loader,
                 "extra_fighters: unit {} offered (first availability read; save object {:#x}, "
                 "mask at {:#x} word0 {:#010x}, stored bit {} = {})",
                 unit, save, save + kMaskOffset, mask0, unit, (mask0 >> (unit & 31)) & 1);
    }
    return 1;
}
#endif

} // namespace

std::optional<std::filesystem::path> PrepareMount(const std::filesystem::path& game_folder) {
    std::scoped_lock lock{g_mutex};
    g_state = State{}; // a fresh start (the emulator may run the game again in this process)
    const auto launcher = ReadText(Common::FS::GetUserPath(Common::FS::PathType::UserDir) /
                                   "jstars" / "launcher.json");
    const Setting setting = ResolveSetting(std::getenv("JSTARS_EXTRA_FIGHTERS"), launcher);
    if (!setting.note.empty()) {
        LOG_WARNING(Loader, "extra_fighters: {}", setting.note);
    }
    if (!setting.on) {
        return std::nullopt; // the default: nothing logged, nothing changed
    }
    if (!Mode::Allows(Mode::Feature::NewFighter)) {
        LOG_INFO(Loader, "extra_fighters: on (from {}) but the mode is Base; stock game",
                 SourceText(setting.source));
        return std::nullopt;
    }
    g_state.requested = true;

    std::filesystem::path folder = Core::FileSys::OverlayPath(game_folder, kFolderSuffix);
    if (const char* dir = std::getenv("JSTARS_EXTRA_FIGHTERS_DIR"); dir != nullptr && *dir) {
        folder = std::filesystem::path(dir);
    }
    const auto manifest = ReadText(folder / kManifestName);
    if (!manifest) {
        LOG_WARNING(Loader, "extra_fighters: on but {} has no {}; stock files, no patches",
                    Common::FS::PathToUTF8String(folder), kManifestName);
        return std::nullopt;
    }
    const PackCheck pack = CheckPack(*manifest, [&](const std::string& rel) {
        std::error_code ec;
        const auto p = folder / std::filesystem::path(rel);
        const auto n = std::filesystem::file_size(p, ec);
        return ec ? std::nullopt : std::optional<std::uint64_t>(n);
    });
    if (!pack.ok) {
        LOG_WARNING(Loader, "extra_fighters: pack refused ({}); stock files, no patches",
                    pack.note);
        return std::nullopt;
    }
    g_state.mounted = true;
    g_state.manifest_digest = pack.manifest_digest;
    LOG_INFO(Loader, "extra_fighters: on (from {}); mounting {} above -mods: {}, manifest {:016x}",
             SourceText(setting.source), Common::FS::PathToUTF8String(folder), pack.note,
             pack.manifest_digest);
    return folder;
}

void OnEbootLoaded(std::uint64_t base, std::uint64_t size) {
    std::scoped_lock lock{g_mutex};
    if (!g_state.mounted || g_state.patched) {
        return;
    }
    // JSTARS_EXTRA_FIGHTERS_PATCH=0: the pack stays mounted, the code is left stock (unit not
    // offered; checks that the game still loads the rebuilt CPKs).
    if (const char* v = std::getenv("JSTARS_EXTRA_FIGHTERS_PATCH"); v != nullptr && *v) {
        if (!ParseBool(v).value_or(true)) {
            LOG_INFO(Loader, "extra_fighters: pack mounted, code patches off "
                             "(JSTARS_EXTRA_FIGHTERS_PATCH=0); unit not offered");
            return;
        }
    }
    Options opt;
    // JSTARS_EXTRA_FIGHTERS_LIST=1: also relocate the list (opt-in; may write the unit's bit into
    // the save when the unlock-style routines run).
    if (const char* v = std::getenv("JSTARS_EXTRA_FIGHTERS_LIST"); v != nullptr && *v) {
        opt.relocate_list = ParseBool(v).value_or(false);
    }
#if (defined(ARCH_X86_64) || defined(_M_X64) || defined(__x86_64__)) && defined(_WIN32)
    opt.host_hook = reinterpret_cast<std::uint64_t>(&UnitAvailableHook);
#endif
    auto* image = reinterpret_cast<std::uint8_t*>(base);
    const Plan plan = BuildPlan(std::span<const std::uint8_t>(image, size), opt);
    if (!plan.ok) {
        LOG_WARNING(Loader,
                    "extra_fighters: eboot not the expected v1.02 ({}); code unchanged, "
                    "unit {} not offered",
                    plan.refusal, opt.unit);
        return;
    }
    ApplyPlan(std::span<std::uint8_t>(image, size), plan);
    for (const auto& line : DescribeTables(plan)) {
        LOG_INFO(Loader, "extra_fighters: patched {}", line);
    }
    LOG_INFO(
        Loader,
        "extra_fighters: {}; availability reader answers 1 for unit {} ({}), save mask "
        "untouched",
        opt.relocate_list
            ? fmt::format("list relocated ({} entries at {:#x})", plan.list.size(), base + kTail)
            : std::string("list not relocated (JSTARS_EXTRA_FIGHTERS_LIST=1 to opt in)"),
        opt.unit, opt.host_hook ? "host hook, logs the first read" : "guest stub");
    g_state.patched = true;
    g_state.list = opt.relocate_list;
}

State Current() {
    std::scoped_lock lock{g_mutex};
    return g_state;
}

std::string CurrentConfigWord() {
    return ConfigWord(Current());
}

std::uint64_t CurrentDigest() {
    return Digest(Current());
}

} // namespace JStars::ExtraFighters
