// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdlib>
#include <fstream>
#include <sstream>

#include "common/logging/log.h"
#include "common/path_util.h"
#include "jstars/mode/mode.h"

namespace JStars::Mode {

namespace {

const Resolved& State() {
    static const Resolved r = [] {
        const char* env = std::getenv("JSTARS_MODE");
        std::optional<std::string> text;
        const auto path =
            Common::FS::GetUserPath(Common::FS::PathType::UserDir) / "jstars" / "launcher.json";
        if (std::ifstream in{path, std::ios::binary}) {
            std::ostringstream ss;
            ss << in.rdbuf();
            text = ss.str();
        }
        Resolved res = Resolve(env, text);
        LOG_INFO(Config, "jstars mode: {} (from {}){}{}", Name(res.mode), SourceName(res.source),
                 res.note.empty() ? "" : "; ", res.note);
        return res;
    }();
    return r;
}

} // namespace

Mode Current() {
    return State().mode;
}

Source CurrentSource() {
    return State().source;
}

bool Allows(Feature f) {
    return Allows(Current(), f);
}

} // namespace JStars::Mode
