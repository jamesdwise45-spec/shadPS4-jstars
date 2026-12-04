// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "diverge.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>

namespace JStars::Net::Diverge {

namespace {

constexpr char kPagesMagic[8] = {'J', 'S', 'D', 'V', 'P', 'G', '0', '1'};
constexpr char kDumpMagic[8] = {'J', 'S', 'D', 'V', 'D', 'P', '0', '1'};
constexpr uint64_t kUnreadable = 0x5eadbeefdeadc0deull;

uint64_t Fold(uint64_t w, std::span<const Image> images) {
    for (size_t i = 0; i < images.size(); ++i) {
        if (w >= images[i].base && w - images[i].base < images[i].size) {
            return (uint64_t(i + 1) << 48) | (w - images[i].base);
        }
    }
    return w;
}

uint64_t Mix(uint64_t h, uint64_t w) {
    h ^= w * 0x9e3779b97f4a7c15ull;
    h = (h << 31) | (h >> 33);
    return h * 0xbf58476d1ce4e5b9ull;
}

bool WriteAll(std::FILE* f, const void* p, size_t n) {
    return std::fwrite(p, 1, n, f) == n;
}

template <class T>
bool Put(std::FILE* f, T v) {
    return WriteAll(f, &v, sizeof v);
}

std::string Trim(std::string s) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
        s.pop_back();
    }
    size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) {
        ++i;
    }
    return s.substr(i);
}

bool ParseU64(const std::string& t, uint64_t& v) {
    const std::string s = Trim(t);
    if (s.empty()) {
        return false;
    }
    char* end = nullptr;
    const unsigned long long x = std::strtoull(s.c_str(), &end, 0);
    if (end == s.c_str() || *end != '\0') {
        return false;
    }
    v = x;
    return true;
}

std::vector<std::string> Split(const std::string& s, char sep) {
    std::vector<std::string> out;
    size_t start = 0;
    for (;;) {
        const size_t p = s.find(sep, start);
        out.push_back(s.substr(start, p == std::string::npos ? std::string::npos : p - start));
        if (p == std::string::npos) {
            return out;
        }
        start = p + 1;
    }
}

} // namespace

uint64_t HashPage(const uint8_t* p, size_t n, std::span<const Image> images) {
    uint64_t h = 0x84222325cbf29ce4ull ^ n;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        std::memcpy(&w, p + i, 8);
        h = Mix(h, Fold(w, images));
    }
    if (i < n) {
        uint64_t w = 0;
        std::memcpy(&w, p + i, n - i);
        h = Mix(h, w);
    }
    return h ^ (h >> 29);
}

std::vector<uint32_t> ParseFrames(const std::string& text) {
    std::vector<uint32_t> out;
    for (const std::string& part : Split(text, ',')) {
        const std::string t0 = Trim(part);
        if (t0.empty()) {
            continue;
        }
        // "A-B/S": every S-th frame from A to B.
        uint64_t step = 1;
        std::string t = t0;
        if (const size_t slash = t.find('/'); slash != std::string::npos) {
            if (!ParseU64(t.substr(slash + 1), step) || step == 0) {
                continue;
            }
            t = t.substr(0, slash);
        }
        const size_t dash = t.find('-');
        uint64_t a = 0, b = 0;
        if (dash == std::string::npos) {
            if (ParseU64(t, a)) {
                b = a;
            } else {
                continue;
            }
        } else if (!ParseU64(t.substr(0, dash), a) || !ParseU64(t.substr(dash + 1), b) || b < a) {
            continue;
        }
        for (uint64_t f = a; f <= b && out.size() < 10000 && f <= 0xFFFFFFFFull; f += step) {
            out.push_back(uint32_t(f));
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

bool ParseRanges(const std::string& text, std::vector<Range>& out, std::string& err) {
    int n = 0;
    for (const std::string& part : Split(text, ',')) {
        const std::string t = Trim(part);
        if (t.empty()) {
            continue;
        }
        const size_t colon = t.find(':');
        uint64_t base = 0, size = 0;
        if (colon == std::string::npos || !ParseU64(t.substr(0, colon), base) ||
            !ParseU64(t.substr(colon + 1), size) || size == 0 || base + size < base) {
            err = "range '" + t + "' is not <addr>:<size>";
            return false;
        }
        out.push_back({"r" + std::to_string(n++), base, size});
    }
    return true;
}

Writer::~Writer() {
    Close();
}

bool Writer::Open(const std::string& dir, std::vector<Range> ranges, std::vector<Image> images, std::string& err) {
    Close();
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    dir_ = dir;
    ranges_.clear();
    for (Range r : ranges) {
        if (r.size == 0) {
            continue;
        }
        const uint64_t end = (r.base + r.size + kPage - 1) & ~(kPage - 1);
        r.base &= ~(kPage - 1);
        r.size = end - r.base;
        ranges_.push_back(std::move(r));
    }
    images_ = std::move(images);
    last_.assign(ranges_.size(), {});
    first_.assign(ranges_.size(), true);
    for (size_t i = 0; i < ranges_.size(); ++i) {
        last_[i].assign(size_t(ranges_[i].size / kPage), 0);
    }
    const std::string rpath = (std::filesystem::path(dir) / "ranges.txt").string();
    std::FILE* rf = std::fopen(rpath.c_str(), "w");
    if (rf == nullptr) {
        err = "cannot write " + rpath;
        return false;
    }
    std::fprintf(rf, "# jstars divergence finder v1: range <id> <name> <base> <size>; image <name> <base> <size>\n");
    for (size_t i = 0; i < ranges_.size(); ++i) {
        std::fprintf(rf, "range %zu %s 0x%llx 0x%llx\n", i, ranges_[i].name.c_str(),
                     (unsigned long long)ranges_[i].base, (unsigned long long)ranges_[i].size);
    }
    for (const Image& im : images_) {
        std::fprintf(rf, "image %s 0x%llx 0x%llx\n", im.name.c_str(), (unsigned long long)im.base,
                     (unsigned long long)im.size);
    }
    std::fclose(rf);
    const std::string ppath = (std::filesystem::path(dir) / "pages.bin").string();
    pages_ = std::fopen(ppath.c_str(), "wb");
    if (pages_ == nullptr) {
        err = "cannot write " + ppath;
        return false;
    }
    std::setvbuf(pages_, nullptr, _IOFBF, 1 << 16);
    WriteAll(pages_, kPagesMagic, sizeof kPagesMagic);
    buf_.resize(kPage);
    frames_ = 0;
    bytes_ = 0;
    return true;
}

size_t Writer::Frame(uint32_t frame, const ReadFn& read) {
    if (pages_ == nullptr) {
        return 0;
    }
    struct Rec {
        uint32_t range;
        uint32_t page;
        uint64_t hash;
    };
    std::vector<Rec> recs;
    for (size_t r = 0; r < ranges_.size(); ++r) {
        auto& last = last_[r];
        for (size_t pg = 0; pg < last.size(); ++pg) {
            const uint64_t addr = ranges_[r].base + pg * kPage;
            const uint64_t h = read(addr, buf_.data(), kPage) ? HashPage(buf_.data(), kPage, images_) : kUnreadable;
            bytes_ += kPage;
            if (first_[r] || h != last[pg]) {
                last[pg] = h;
                recs.push_back({uint32_t(r), uint32_t(pg), h});
            }
        }
        first_[r] = false;
    }
    Put<uint32_t>(pages_, frame);
    Put<uint32_t>(pages_, uint32_t(recs.size()));
    for (const Rec& c : recs) {
        Put<uint32_t>(pages_, c.range);
        Put<uint32_t>(pages_, c.page);
        Put<uint64_t>(pages_, c.hash);
    }
    std::fflush(pages_); // the runner may kill the process at the end
    ++frames_;
    return recs.size();
}

bool Writer::Dump(uint32_t frame, const ReadFn& read, std::string& err) {
    const std::string path = (std::filesystem::path(dir_) / ("dump_" + std::to_string(frame) + ".bin")).string();
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (f == nullptr) {
        err = "cannot write " + path;
        return false;
    }
    bool ok = WriteAll(f, kDumpMagic, sizeof kDumpMagic) && Put<uint32_t>(f, frame) &&
              Put<uint32_t>(f, uint32_t(ranges_.size()));
    for (size_t r = 0; ok && r < ranges_.size(); ++r) {
        ok = Put<uint32_t>(f, uint32_t(r)) && Put<uint32_t>(f, 0) && Put<uint64_t>(f, ranges_[r].base) &&
             Put<uint64_t>(f, ranges_[r].size);
        for (uint64_t off = 0; ok && off < ranges_[r].size; off += kPage) {
            if (!read(ranges_[r].base + off, buf_.data(), kPage)) {
                std::fill(buf_.begin(), buf_.end(), uint8_t(0xCD));
            }
            ok = WriteAll(f, buf_.data(), kPage);
        }
    }
    std::fclose(f);
    if (!ok) {
        err = "short write to " + path;
    }
    return ok;
}

void Writer::Close() {
    if (pages_ != nullptr) {
        std::fclose(pages_);
        pages_ = nullptr;
    }
}

bool ReadPages(const std::string& path, Replay& out, std::string& err) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (f == nullptr) {
        err = "cannot read " + path;
        return false;
    }
    char magic[8];
    if (std::fread(magic, 1, 8, f) != 8 || std::memcmp(magic, kPagesMagic, 8) != 0) {
        std::fclose(f);
        err = path + ": not a pages file";
        return false;
    }
    std::vector<std::vector<uint64_t>> state;
    for (;;) {
        uint32_t hdr[2];
        if (std::fread(hdr, 4, 2, f) != 2) {
            break;
        }
        bool ok = true;
        for (uint32_t i = 0; i < hdr[1]; ++i) {
            uint32_t rp[2];
            uint64_t h;
            if (std::fread(rp, 4, 2, f) != 2 || std::fread(&h, 8, 1, f) != 1) {
                ok = false;
                break;
            }
            if (rp[0] >= 4096 || rp[1] >= (1u << 24)) {
                ok = false;
                break;
            }
            if (state.size() <= rp[0]) {
                state.resize(rp[0] + 1);
            }
            if (state[rp[0]].size() <= rp[1]) {
                state[rp[0]].resize(rp[1] + 1, 0);
            }
            state[rp[0]][rp[1]] = h;
        }
        if (!ok) {
            break; // a record cut short by a kill: keep the frames before it
        }
        out.frames.push_back(hdr[0]);
        out.states.push_back(state);
    }
    std::fclose(f);
    return true;
}

} // namespace JStars::Net::Diverge
