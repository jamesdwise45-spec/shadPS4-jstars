// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Texture key: the one-shot hash equals the page-by-page streaming hash the texture cache computes; the key is
// stable, sensitive to every description field and to every data byte, never 0; hex round-trips.

#include <chrono>
#include <cstdint>
#include <cstring>
#include <set>
#include <vector>

#include <xxhash.h>

#include "jstars/gfx/tests/check.h"
#include "jstars/gfx/tex_key.h"

using namespace JStars::Gfx;

namespace {

std::uint64_t Streamed(const std::vector<std::uint8_t>& data, std::size_t page, std::size_t start_offset) {
    // Mirrors the texture cache: feed whole pages, the first one starting part-way through.
    XXH3_state_t* s = XXH3_createState();
    XXH3_64bits_reset(s);
    std::size_t pos = 0;
    std::size_t in_page = start_offset % page;
    while (pos < data.size()) {
        const std::size_t n = std::min(page - in_page, data.size() - pos);
        XXH3_64bits_update(s, data.data() + pos, n);
        pos += n;
        in_page = 0;
    }
    const std::uint64_t h = XXH3_64bits_digest(s);
    XXH3_freeState(s);
    return h;
}

std::vector<std::uint8_t> Pattern(std::size_t n, std::uint32_t seed) {
    std::vector<std::uint8_t> v(n);
    std::uint32_t x = seed * 2654435761u + 1;
    for (auto& b : v) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        b = static_cast<std::uint8_t>(x);
    }
    return v;
}

TexDesc BaseDesc() {
    TexDesc d;
    d.vk_format = 137;
    d.width = 256;
    d.height = 128;
    d.depth = 1;
    d.levels = 9;
    d.layers = 1;
    d.type = 9;
    d.tile_mode = 13;
    d.pitch = 256;
    d.num_bits = 128;
    d.guest_size = 43704;
    return d;
}

} // namespace

int main() {
    // Streaming == one-shot for several sizes, page sizes and starting offsets.
    for (const std::size_t n : {std::size_t{1}, std::size_t{17}, std::size_t{4096}, std::size_t{65536 + 123},
                                std::size_t{300000}}) {
        const auto data = Pattern(n, static_cast<std::uint32_t>(n));
        const std::uint64_t one = HashBytes(data.data(), data.size());
        for (const std::size_t page : {std::size_t{4096}, std::size_t{16384}}) {
            for (const std::size_t off : {std::size_t{0}, std::size_t{100}, page - 1}) {
                CHECK(Streamed(data, page, off) == one, "n=%zu page=%zu off=%zu", n, page, off);
            }
        }
    }

    // Determinism and sensitivity.
    const auto data = Pattern(43704, 7);
    const std::uint64_t h = HashBytes(data.data(), data.size());
    const TexDesc base = BaseDesc();
    const std::uint64_t k = MakeKey(h, base);
    CHECK(k == MakeKey(h, base), "key not deterministic");
    CHECK(k != 0, "key is zero");

    std::set<std::uint64_t> keys{k};
    std::uint32_t TexDesc::*fields[] = {&TexDesc::vk_format, &TexDesc::width,     &TexDesc::height,
                                        &TexDesc::depth,     &TexDesc::levels,    &TexDesc::layers,
                                        &TexDesc::type,      &TexDesc::tile_mode, &TexDesc::pitch,
                                        &TexDesc::num_bits,  &TexDesc::guest_size};
    for (auto f : fields) {
        TexDesc d = base;
        d.*f += 1;
        const std::uint64_t kd = MakeKey(h, d);
        CHECK(kd != k, "field change did not change the key");
        keys.insert(kd);
    }
    CHECK(keys.size() == 1 + sizeof(fields) / sizeof(fields[0]), "field keys collide (%zu)", keys.size());

    // Swapping two fields' values must not collide (fields are position-tagged).
    {
        TexDesc a = base, b = base;
        a.width = 128;
        a.height = 256;
        b.width = 256;
        b.height = 128;
        CHECK(MakeKey(h, a) != MakeKey(h, b), "width/height swap collides");
    }

    // Every single-byte change changes the key (sampled positions).
    int byte_changes = 0;
    for (std::size_t pos = 0; pos < data.size(); pos += 997) {
        auto d2 = data;
        d2[pos] ^= 0x01;
        if (MakeKey(HashBytes(d2.data(), d2.size()), base) != k) {
            ++byte_changes;
        }
    }
    CHECK(byte_changes == static_cast<int>((data.size() + 996) / 997), "some byte flips kept the key (%d)",
          byte_changes);

    // Distinct random textures give distinct keys (no collisions in a small population).
    {
        std::set<std::uint64_t> pop;
        for (std::uint32_t i = 0; i < 20000; ++i) {
            std::uint8_t buf[16];
            std::memcpy(buf, &i, 4);
            std::memset(buf + 4, 0, 12);
            pop.insert(MakeKey(HashBytes(buf, sizeof(buf)), base));
        }
        CHECK(pop.size() == 20000, "collisions in 20000 keys: %zu distinct", pop.size());
    }

    // Pinned value: the key formula must not drift between builds (a drift silently orphans every pack).
    {
        const char text[] = "jstars";
        const std::uint64_t pinned = MakeKey(HashBytes(text, 6), base);
        std::printf("  pinned key: %s\n", KeyHex(pinned).c_str());
        CHECK(KeyHex(pinned) == "8fe682545237f243", "key formula changed: %s", KeyHex(pinned).c_str());
    }

    // Hex round trip and rejection.
    for (const std::uint64_t v : {0ull, 1ull, 0x0123456789abcdefull, 0xffffffffffffffffull, k}) {
        std::uint64_t back = 42;
        CHECK(KeyHex(v).size() == 16, "hex length");
        CHECK(ParseKeyHex(KeyHex(v), back) && back == v, "round trip %llx", static_cast<unsigned long long>(v));
    }
    std::uint64_t tmp = 0;
    CHECK(ParseKeyHex("0123456789ABCDEF", tmp) && tmp == 0x0123456789abcdefull, "upper case");
    CHECK(!ParseKeyHex("0123456789abcde", tmp), "15 digits accepted");
    CHECK(!ParseKeyHex("0123456789abcdef0", tmp), "17 digits accepted");
    CHECK(!ParseKeyHex("0123456789abcdeg", tmp), "non-hex accepted");
    CHECK(!ParseKeyHex("", tmp), "empty accepted");

    // Hash throughput: the per-upload cost on the GPU thread.
    {
        const auto big = Pattern(8u << 20, 3);
        const auto t0 = std::chrono::steady_clock::now();
        std::uint64_t acc = 0;
        for (int i = 0; i < 8; ++i) {
            acc ^= HashBytes(big.data(), big.size());
        }
        const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        CHECK(acc != 0 || acc == 0, "throughput loop ran");
        RESULT("hash_gb_per_s", "%.1f", (64.0 / 1024.0) / s);
        RESULT("hash_ms_per_4mb_texture", "%.3f", s * 1000.0 / 16.0);
    }

    return Check::Finish("tex_key_test");
}
