// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <bit>
#include <cstring>

#include "jstars/assets/cpk.h"

namespace JStars::Assets {

Bytes UtfUnmask(ByteView buf) {
    Bytes out(buf.size());
    std::uint8_t m = 0x5F;
    for (std::size_t i = 0; i < buf.size(); ++i) {
        out[i] = buf[i] ^ m;
        m = static_cast<std::uint8_t>(m * 0x15);
    }
    return out;
}

UtfTable ReadUtf(ByteView in) {
    Bytes unmasked;
    ByteView buf = in;
    if (!StartsWith(buf, "@UTF")) {
        unmasked = UtfUnmask(in);
        buf = unmasked;
        if (!StartsWith(buf, "@UTF")) {
            throw FormatError("not an @UTF table");
        }
    }
    constexpr std::size_t base = 8;
    const std::size_t rows_off = BE16(buf, 10) + base;
    const std::size_t strs_off = BE32(buf, 12) + base;
    const std::size_t data_off = BE32(buf, 16) + base;
    const std::uint32_t name_off = BE32(buf, 20);
    const std::uint16_t ncols = BE16(buf, 24);
    const std::uint16_t row_w = BE16(buf, 26);
    const std::uint32_t nrows = BE32(buf, 28);

    const auto cstr = [&](std::uint32_t off) {
        const std::size_t p = strs_off + off;
        if (p > buf.size()) {
            throw FormatError("@UTF string out of range");
        }
        const auto* b = buf.data() + p;
        const auto* e = std::find(b, buf.data() + buf.size(), std::uint8_t{0});
        if (e == buf.data() + buf.size()) {
            throw FormatError("@UTF string not terminated");
        }
        return std::string(reinterpret_cast<const char*>(b), static_cast<std::size_t>(e - b));
    };
    // Reads one value of type t at pos; returns its size in the row.
    const auto value = [&](int t, std::size_t pos, UtfValue& v) -> std::size_t {
        switch (t) {
        case 0:
            Need(buf, pos, 1);
            v.kind = UtfValue::Kind::Int, v.u = buf[pos];
            return 1;
        case 1:
            Need(buf, pos, 1);
            v.kind = UtfValue::Kind::Int;
            v.u = static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int8_t>(buf[pos])));
            return 1;
        case 2:
            v.kind = UtfValue::Kind::Int, v.u = BE16(buf, pos);
            return 2;
        case 3:
            v.kind = UtfValue::Kind::Int;
            v.u = static_cast<std::uint64_t>(
                static_cast<std::int64_t>(static_cast<std::int16_t>(BE16(buf, pos))));
            return 2;
        case 4:
            v.kind = UtfValue::Kind::Int, v.u = BE32(buf, pos);
            return 4;
        case 5:
            v.kind = UtfValue::Kind::Int;
            v.u = static_cast<std::uint64_t>(
                static_cast<std::int64_t>(static_cast<std::int32_t>(BE32(buf, pos))));
            return 4;
        case 6:
        case 7:
            v.kind = UtfValue::Kind::Int, v.u = BE64(buf, pos);
            return 8;
        case 8:
            v.kind = UtfValue::Kind::Float;
            v.f = static_cast<double>(std::bit_cast<float>(BE32(buf, pos)));
            return 4;
        case 0xA:
            v.kind = UtfValue::Kind::String, v.s = cstr(BE32(buf, pos));
            return 4;
        case 0xB: {
            const std::size_t o = BE32(buf, pos), n = BE32(buf, pos + 4);
            const ByteView d = Slice(buf, data_off + o, data_off + o + n);
            v.kind = UtfValue::Kind::Data, v.data.assign(d.begin(), d.end());
            return 8;
        }
        default:
            throw FormatError("bad @UTF column type");
        }
    };

    struct Col {
        std::string name;
        std::uint8_t flags;
        UtfValue constant;
    };
    std::vector<Col> cols;
    std::size_t pos = 32;
    for (int c = 0; c < ncols; ++c) {
        Need(buf, pos, 5);
        Col col{cstr(BE32(buf, pos + 1)), buf[pos], {}};
        pos += 5;
        if ((col.flags & 0xF0) == 0x30) {
            pos += value(col.flags & 0x0F, pos, col.constant);
        }
        cols.push_back(std::move(col));
    }
    UtfTable t;
    t.name = cstr(name_off);
    t.rows.reserve(nrows);
    for (std::uint32_t r = 0; r < nrows; ++r) {
        std::size_t p = rows_off + static_cast<std::size_t>(r) * row_w;
        UtfRow row;
        for (const auto& col : cols) {
            const int st = col.flags & 0xF0;
            UtfValue v;
            if (st == 0x50) {
                p += value(col.flags & 0x0F, p, v);
            } else if (st == 0x30) {
                v = col.constant;
            }
            row[col.name] = std::move(v);
        }
        t.rows.push_back(std::move(row));
    }
    return t;
}

Bytes Crilayla(ByteView data) {
    if (!StartsWith(data, "CRILAYLA")) {
        throw FormatError("not CRILAYLA");
    }
    const std::uint32_t usize = LE32(data, 8);
    const std::uint32_t hoff = LE32(data, 12);
    const ByteView prefix = Slice(data, 0x10 + std::size_t{hoff}, 0x10 + std::size_t{hoff} + 0x100);
    Bytes out(usize);
    std::int64_t pos = 0x10 + std::int64_t{hoff} - 1;
    std::uint32_t cur = 0;
    int left = 0;
    const auto bits = [&](int n) {
        std::uint32_t v = 0;
        while (n) {
            if (left == 0) {
                if (pos < 0 || static_cast<std::uint64_t>(pos) >= data.size()) {
                    throw FormatError("CRILAYLA: bit stream cut short");
                }
                cur = data[static_cast<std::size_t>(pos)];
                --pos;
                left = 8;
            }
            const int take = std::min(n, left);
            v = (v << take) | ((cur >> (left - take)) & ((1u << take) - 1));
            left -= take;
            n -= take;
        }
        return v;
    };
    std::int64_t w = std::int64_t{usize} - 1;
    while (w >= 0) {
        if (bits(1)) {
            const std::int64_t off = std::int64_t{bits(13)} + 3;
            std::int64_t ln = 3;
            bool more = true;
            for (const int n : {2, 3, 5, 8}) {
                const std::uint32_t v = bits(n);
                ln += v;
                if (v != (1u << n) - 1) {
                    more = false;
                    break;
                }
            }
            if (more) {
                while (true) {
                    const std::uint32_t v = bits(8);
                    ln += v;
                    if (v != 0xFF) {
                        break;
                    }
                }
            }
            for (std::int64_t k = 0; k < ln && w >= 0; ++k) {
                if (w + off >= static_cast<std::int64_t>(usize)) {
                    throw FormatError("CRILAYLA: bad back reference");
                }
                out[static_cast<std::size_t>(w)] = out[static_cast<std::size_t>(w + off)];
                --w;
            }
        } else {
            out[static_cast<std::size_t>(w)] = static_cast<std::uint8_t>(bits(8));
            --w;
        }
    }
    Bytes res(prefix.begin(), prefix.end());
    res.insert(res.end(), out.begin(), out.end());
    return res;
}

Cpk::Cpk(const std::filesystem::path& path) : f_(path, std::ios::binary) {
    if (!f_) {
        throw FormatError("cannot open " + path.filename().string());
    }
    f_.seekg(0, std::ios::end);
    file_size_ = static_cast<std::uint64_t>(f_.tellg());
    const Bytes head = ReadAt(0, 16);
    if (!StartsWith(head, "CPK ")) {
        throw FormatError("not a CPK");
    }
    const UtfTable header = ReadUtf(ReadAt(16, LE64(head, 8)));
    if (header.rows.empty()) {
        throw FormatError("CPK header has no rows");
    }
    const auto& h = header.rows[0];
    const auto get = [](const UtfRow& r, const char* k) {
        const auto it = r.find(k);
        return it == r.end() ? std::uint64_t{0} : it->second.Int();
    };
    const std::uint64_t toc = get(h, "TocOffset");
    if (toc == 0) {
        throw FormatError("CPK without TOC (ITOC-only archives are not handled)");
    }
    const Bytes th = ReadAt(toc, 16);
    const UtfTable trows = ReadUtf(ReadAt(toc + 16, LE64(th, 8)));
    std::uint64_t content = get(h, "ContentOffset");
    if (content == 0) {
        content = toc;
    }
    const std::uint64_t base = std::min(toc, content);
    for (const auto& r : trows.rows) {
        const auto str = [&](const char* k) {
            const auto it = r.find(k);
            return it == r.end() || it->second.kind != UtfValue::Kind::String ? std::string()
                                                                             : it->second.s;
        };
        const std::string d = str("DirName");
        CpkEntry e;
        e.name = (d.empty() ? std::string() : d + "/") + str("FileName");
        e.offset = base + get(r, "FileOffset");
        e.size = get(r, "FileSize");
        e.extract = get(r, "ExtractSize");
        if (e.extract == 0) {
            e.extract = e.size;
        }
        files_.push_back(std::move(e));
    }
}

const CpkEntry* Cpk::Find(const std::string& name) const {
    // the last entry of a name wins, as in a name -> entry map
    const CpkEntry* found = nullptr;
    for (const auto& e : files_) {
        if (e.name == name) {
            found = &e;
        }
    }
    return found;
}

Bytes Cpk::ReadAt(std::uint64_t offset, std::uint64_t size) {
    if (offset > file_size_) {
        return {};
    }
    size = std::min(size, file_size_ - offset);
    Bytes out(static_cast<std::size_t>(size));
    f_.clear();
    f_.seekg(static_cast<std::streamoff>(offset));
    f_.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(size));
    if (static_cast<std::uint64_t>(f_.gcount()) != size) {
        throw FormatError("CPK read failed");
    }
    return out;
}

Bytes Cpk::Read(const CpkEntry& e) {
    Bytes data = ReadAt(e.offset, e.size);
    if (StartsWith(data, "CRILAYLA")) {
        return Crilayla(data);
    }
    return data;
}

} // namespace JStars::Assets
