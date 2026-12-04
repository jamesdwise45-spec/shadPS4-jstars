// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include "jstars/assets/bytes.h"

// CRI CPK archives: the @UTF tables (including the XOR-masked form), CRILAYLA compression and the
// file table. Algorithms follow public format descriptions (hcs's CPK notes); no code taken from
// any other project.
namespace JStars::Assets {

struct UtfValue {
    enum class Kind { None, Int, Float, String, Data };
    Kind kind = Kind::None;
    std::uint64_t u = 0; // integers (signed ones sign-extended)
    double f = 0.0;
    std::string s;
    Bytes data;

    /// The integer value, 0 when the column is absent or not an integer.
    std::uint64_t Int() const {
        return kind == Kind::Int ? u : 0;
    }
};

using UtfRow = std::map<std::string, UtfValue>;

struct UtfTable {
    std::string name;
    std::vector<UtfRow> rows;
};

/// Undoes the @UTF XOR mask (seed 0x5F, multiplier 0x15).
Bytes UtfUnmask(ByteView buf);
/// Parses an @UTF table (masked or not).
UtfTable ReadUtf(ByteView buf);
/// Expands a CRILAYLA block (bits read backwards, output written backwards, raw 0x100-byte prefix).
Bytes Crilayla(ByteView data);

struct CpkEntry {
    std::string name; // "dir/file"
    std::uint64_t offset = 0;
    std::uint64_t size = 0;
    std::uint64_t extract = 0;
};

class Cpk {
public:
    /// Opens a CPK and reads its file table. Throws FormatError (or std::ios_base::failure).
    explicit Cpk(const std::filesystem::path& path);

    const std::vector<CpkEntry>& Files() const {
        return files_;
    }
    /// The entry with this exact name, or nullptr.
    const CpkEntry* Find(const std::string& name) const;
    /// The entry's bytes, CRILAYLA expanded.
    Bytes Read(const CpkEntry& e);

private:
    Bytes ReadAt(std::uint64_t offset, std::uint64_t size);

    std::ifstream f_;
    std::uint64_t file_size_ = 0;
    std::vector<CpkEntry> files_;
};

} // namespace JStars::Assets
