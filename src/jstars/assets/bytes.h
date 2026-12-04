// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

// Small helpers shared by the asset readers: byte buffers, bounds-checked loads and the one error
// type every reader throws for data it cannot read.
namespace JStars::Assets {

using Bytes = std::vector<std::uint8_t>;
using ByteView = std::span<const std::uint8_t>;

/// Thrown for data that is not in the expected format (or is cut short).
struct FormatError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

/// data[a, b) clamped to the buffer, like a slice.
inline ByteView Slice(ByteView data, std::size_t a, std::size_t b) {
    if (a > data.size()) {
        a = data.size();
    }
    if (b > data.size()) {
        b = data.size();
    }
    if (b < a) {
        b = a;
    }
    return data.subspan(a, b - a);
}

inline void Need(ByteView data, std::size_t pos, std::size_t n) {
    if (pos > data.size() || data.size() - pos < n) {
        throw FormatError("data cut short");
    }
}

inline std::uint32_t BE32(ByteView d, std::size_t p) {
    Need(d, p, 4);
    return (std::uint32_t{d[p]} << 24) | (std::uint32_t{d[p + 1]} << 16) |
           (std::uint32_t{d[p + 2]} << 8) | d[p + 3];
}
inline std::uint16_t BE16(ByteView d, std::size_t p) {
    Need(d, p, 2);
    return static_cast<std::uint16_t>((d[p] << 8) | d[p + 1]);
}
inline std::uint64_t BE64(ByteView d, std::size_t p) {
    return (std::uint64_t{BE32(d, p)} << 32) | BE32(d, p + 4);
}
inline std::uint32_t LE32(ByteView d, std::size_t p) {
    Need(d, p, 4);
    return std::uint32_t{d[p]} | (std::uint32_t{d[p + 1]} << 8) | (std::uint32_t{d[p + 2]} << 16) |
           (std::uint32_t{d[p + 3]} << 24);
}
inline std::uint16_t LE16(ByteView d, std::size_t p) {
    Need(d, p, 2);
    return static_cast<std::uint16_t>(d[p] | (d[p + 1] << 8));
}
inline std::uint64_t LE64(ByteView d, std::size_t p) {
    return std::uint64_t{LE32(d, p)} | (std::uint64_t{LE32(d, p + 4)} << 32);
}

/// True if data starts with the bytes of `magic`.
inline bool StartsWith(ByteView data, std::string_view magic) {
    if (data.size() < magic.size()) {
        return false;
    }
    for (std::size_t i = 0; i < magic.size(); ++i) {
        if (data[i] != static_cast<std::uint8_t>(magic[i])) {
            return false;
        }
    }
    return true;
}

/// Bytes up to the first NUL (or the end), as text. Bytes above 0x7F become U+FFFD, the way an
/// ASCII decode with replacement reads them.
inline std::string CString(ByteView data, std::size_t pos) {
    std::string out;
    for (std::size_t i = pos; i < data.size() && data[i] != 0; ++i) {
        if (data[i] < 0x80) {
            out.push_back(static_cast<char>(data[i]));
        } else {
            out += "\xEF\xBF\xBD";
        }
    }
    return out;
}

} // namespace JStars::Assets
