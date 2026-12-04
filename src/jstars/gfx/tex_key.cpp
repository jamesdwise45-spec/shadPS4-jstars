// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "jstars/gfx/tex_key.h"

#include <xxhash.h>

namespace JStars::Gfx {

namespace {

constexpr std::uint64_t Mix(std::uint64_t x) {
    // splitmix64 finaliser
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

} // namespace

std::uint64_t HashBytes(const void* data, std::size_t size) {
    return XXH3_64bits(data, size);
}

std::uint64_t MakeKey(std::uint64_t data_hash, const TexDesc& d) {
    const std::uint32_t fields[] = {kKeyVersion, d.vk_format, d.width,     d.height, d.depth,    d.levels,
                                    d.layers,    d.type,      d.tile_mode, d.pitch,  d.num_bits, d.guest_size};
    std::uint64_t h = Mix(data_hash);
    std::uint64_t i = 1;
    for (const std::uint32_t f : fields) {
        h = Mix(h ^ (static_cast<std::uint64_t>(f) | (i << 40)));
        ++i;
    }
    return h ? h : 1;
}

std::string KeyHex(std::uint64_t key) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string s(16, '0');
    for (int i = 15; i >= 0; --i) {
        s[static_cast<std::size_t>(i)] = kDigits[key & 0xF];
        key >>= 4;
    }
    return s;
}

bool ParseKeyHex(std::string_view text, std::uint64_t& key) {
    if (text.size() != 16) {
        return false;
    }
    std::uint64_t v = 0;
    for (const char c : text) {
        std::uint64_t n;
        if (c >= '0' && c <= '9') {
            n = static_cast<std::uint64_t>(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            n = static_cast<std::uint64_t>(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            n = static_cast<std::uint64_t>(c - 'A' + 10);
        } else {
            return false;
        }
        v = (v << 4) | n;
    }
    key = v;
    return true;
}

} // namespace JStars::Gfx
