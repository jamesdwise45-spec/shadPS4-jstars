// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// wire.h -- bounded little-endian byte writer/reader. Every read is checked; a failed read latches !Ok() and returns 0,
// so a parser can read straight through and test Ok() once. No allocation.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace JStars::Netcore {

class Writer {
public:
    Writer(uint8_t* buf, size_t cap) : buf_(buf), cap_(cap) {}
    void U8(uint8_t v) {
        if (Need(1))
            buf_[pos_++] = v;
    }
    void U16(uint16_t v) {
        if (!Need(2))
            return;
        buf_[pos_++] = uint8_t(v);
        buf_[pos_++] = uint8_t(v >> 8);
    }
    void U32(uint32_t v) {
        if (!Need(4))
            return;
        for (int i = 0; i < 4; ++i)
            buf_[pos_++] = uint8_t(v >> (8 * i));
    }
    void U64(uint64_t v) {
        if (!Need(8))
            return;
        for (int i = 0; i < 8; ++i)
            buf_[pos_++] = uint8_t(v >> (8 * i));
    }
    void VarU(uint32_t v) {
        while (v >= 0x80) {
            U8(uint8_t(v | 0x80));
            v >>= 7;
        }
        U8(uint8_t(v));
    }
    void VarS(int32_t v) { VarU((uint32_t(v) << 1) ^ (0u - (uint32_t(v) >> 31))); }
    void Bytes(const void* p, size_t n) {
        if (!Need(n))
            return;
        if (n)
            std::memcpy(buf_ + pos_, p, n);
        pos_ += n;
    }
    // Overwrite a u16 written earlier (section length back-patch).
    void PatchU16(size_t at, uint16_t v) {
        if (ok_ && at + 2 <= pos_) {
            buf_[at] = uint8_t(v);
            buf_[at + 1] = uint8_t(v >> 8);
        }
    }
    size_t Size() const { return pos_; }
    bool Ok() const { return ok_; }
    size_t Remaining() const { return ok_ ? cap_ - pos_ : 0; }
    const uint8_t* Data() const { return buf_; }
    void Rewind(size_t n) {
        if (n <= pos_) {
            pos_ = n;
            ok_ = true;
        }
    }

private:
    bool Need(size_t n) {
        if (!ok_ || cap_ - pos_ < n) {
            ok_ = false;
            return false;
        }
        return true;
    }
    uint8_t* buf_;
    size_t cap_;
    size_t pos_ = 0;
    bool ok_ = true;
};

class Reader {
public:
    Reader(const uint8_t* p, size_t n) : p_(p), n_(p ? n : 0) {}
    uint8_t U8() { return Need(1) ? p_[pos_++] : 0; }
    uint16_t U16() {
        if (!Need(2))
            return 0;
        uint16_t v = uint16_t(p_[pos_] | (p_[pos_ + 1] << 8));
        pos_ += 2;
        return v;
    }
    uint32_t U32() {
        if (!Need(4))
            return 0;
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i)
            v |= uint32_t(p_[pos_ + i]) << (8 * i);
        pos_ += 4;
        return v;
    }
    uint64_t U64() {
        if (!Need(8))
            return 0;
        uint64_t v = 0;
        for (int i = 0; i < 8; ++i)
            v |= uint64_t(p_[pos_ + i]) << (8 * i);
        pos_ += 8;
        return v;
    }
    uint32_t VarU() {
        uint32_t v = 0;
        for (int i = 0; i < 5; ++i) {
            const uint8_t b = U8();
            if (!ok_)
                return 0;
            if (i == 4 && (b & 0xF0)) {
                ok_ = false;
                return 0;
            }
            v |= uint32_t(b & 0x7F) << (7 * i);
            if (!(b & 0x80))
                return v;
        }
        ok_ = false;
        return 0;
    }
    int32_t VarS() {
        const uint32_t u = VarU();
        return int32_t((u >> 1) ^ (0u - (u & 1u)));
    }
    bool Bytes(void* out, size_t n) {
        if (!Need(n))
            return false;
        if (n)
            std::memcpy(out, p_ + pos_, n);
        pos_ += n;
        return true;
    }
    // A bounded sub-reader over the next n bytes (advances this reader).
    Reader Sub(size_t n) {
        if (!Need(n))
            return Reader(nullptr, 0, false);
        Reader r(p_ + pos_, n);
        pos_ += n;
        return r;
    }
    void Fail() { ok_ = false; }
    bool Ok() const { return ok_; }
    bool AtEnd() const { return pos_ >= n_; }
    size_t Remaining() const { return n_ - pos_; }
    size_t Pos() const { return pos_; }

private:
    Reader(const uint8_t* p, size_t n, bool ok) : p_(p), n_(n), ok_(ok) {}
    bool Need(size_t n) {
        if (!ok_ || n_ - pos_ < n) {
            ok_ = false;
            return false;
        }
        return true;
    }
    const uint8_t* p_;
    size_t n_;
    size_t pos_ = 0;
    bool ok_ = true;
};

} // namespace JStars::Netcore
