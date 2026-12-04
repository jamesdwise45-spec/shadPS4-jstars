// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

#include "jstars/net/join_code.h"

// The Join page's code check (launcher_model.h CodeCheck): the netplay join code read the same
// forgiving way the game reads it (net/join_code.h: case, spaces and dashes do not matter, O reads
// as 0, I and L as 1), including its two check characters.
namespace JStars::Launcher {

inline std::string JoinCheck(const std::string& typed, std::string* pretty) {
    Net::JoinInfo info;
    const Net::JoinCodeError e = Net::DecodeJoinCode(typed, info);
    if (e != Net::JoinCodeError::Ok) {
        return Net::JoinCodeErrorText(e);
    }
    if (pretty != nullptr) {
        *pretty = Net::EncodeJoinCode(info);
    }
    return {};
}

} // namespace JStars::Launcher
