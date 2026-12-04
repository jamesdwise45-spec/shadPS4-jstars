// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <string>
#include <thread>

#include "common/logging/log.h"
#include "common/path_util.h"
#include "common/singleton.h"
#include "common/thread.h"
#include "core/file_sys/fs.h"
#include "jstars/assets/hub_art_builder.h"
#include "jstars/assets/hub_art_job.h"

namespace JStars::Assets::HubArtJob {

namespace {

namespace fs = std::filesystem;

enum State : int { Idle, Checked, Running, Finished, Taken };
std::atomic<int> g_state{Idle};

fs::path GameDir() {
    if (const char* v = std::getenv("JSTARS_GAME_DIR"); v != nullptr && *v != '\0') {
        return fs::path(v);
    }
    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    return mnt->GetHostPath("/app0");
}

void Run(fs::path data_dir, fs::path art_dir) {
    Common::SetCurrentThreadName("JStars:HubArt");
    Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
    const auto t0 = std::chrono::steady_clock::now();
    try {
        const BuildResult r = PrepareHubArt(data_dir, art_dir);
        const double secs =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        LOG_INFO(Lib_Pad,
                 "jstars hub: menu art prepared from the game copy in {:.1f} s: {} sprites, {} launcher "
                 "sprites, font {}, in {}",
                 secs, r.sprites, r.launcher_sprites, r.font ? "yes" : "no",
                 Common::FS::PathToUTF8String(art_dir));
        if (!r.missing.empty()) {
            std::string list;
            for (const auto& m : r.missing) {
                list += (list.empty() ? "" : ", ") + m;
            }
            LOG_WARNING(Lib_Pad, "jstars hub: menu art left out (drawn as nothing): {}", list);
        }
        if (!r.launcher_missing.empty()) {
            std::string list;
            for (const auto& m : r.launcher_missing) {
                list += (list.empty() ? "" : ", ") + m;
            }
            LOG_WARNING(Lib_Pad, "jstars hub: launcher art left out (the launcher keeps its plain page): {}",
                        list);
        }
    } catch (const std::exception& e) {
        LOG_ERROR(Lib_Pad, "jstars hub: could not prepare the menu art from {}: {}",
                  Common::FS::PathToUTF8String(data_dir), e.what());
    }
    g_state.store(Finished);
}

} // namespace

bool StartIfNeeded(const fs::path& art_dir, bool dir_from_env) {
    int expected = Idle;
    if (!g_state.compare_exchange_strong(expected, Checked)) {
        return expected == Running;
    }
    try {
        const bool need = dir_from_env ? !fs::exists(art_dir / "manifest.json") : NeedsBuild(art_dir);
        if (!need) {
            return false;
        }
        const fs::path game = GameDir();
        const auto data = FindGameData(game);
        if (!data) {
            LOG_WARNING(Lib_Pad, "jstars hub: menu art needs preparing but no game data was found under {}",
                        Common::FS::PathToUTF8String(game));
            return false;
        }
        LOG_INFO(Lib_Pad, "jstars hub: preparing the menu art from {} into {}",
                 Common::FS::PathToUTF8String(*data), Common::FS::PathToUTF8String(art_dir));
        g_state.store(Running);
        std::thread(Run, *data, art_dir).detach();
        return true;
    } catch (const std::exception& e) {
        LOG_ERROR(Lib_Pad, "jstars hub: could not start preparing the menu art: {}", e.what());
        g_state.store(Checked);
        return false;
    }
}

bool TakeFinished() {
    int expected = Finished;
    return g_state.compare_exchange_strong(expected, Taken);
}

} // namespace JStars::Assets::HubArtJob
