// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

#include "jstars/net/join_code.h"
#include "jstars/net/traversal/ladder_code.h"

// The Join page's code check (launcher_model.h CodeCheck): the netplay join code read the same
// forgiving way the game reads it (net/join_code.h: case, spaces and dashes do not matter, O reads
// as 0, I and L as 1), including its two check characters. Both formats: 2 (the connection ladder's code with every
// address of the host, traversal/ladder_code.h) and 1 (one address, older builds).
namespace JStars::Launcher {

inline std::string JoinCheck(const std::string& typed, std::string* pretty) {
    Net::Traversal::LadderCode code;
    const Net::JoinCodeError e = Net::Traversal::DecodeLadderCode(typed, code);
    if (e != Net::JoinCodeError::Ok) {
        return Net::JoinCodeErrorText(e);
    }
    if (pretty != nullptr) {
        Net::JoinInfo info;
        if (code.version == Net::Traversal::kLadderCodeVersion) {
            *pretty = Net::Traversal::EncodeLadderCode(code);
        } else if (Net::DecodeJoinCode(typed, info) == Net::JoinCodeError::Ok) {
            *pretty = Net::EncodeJoinCode(info);
        }
    }
    return {};
}

} // namespace JStars::Launcher
