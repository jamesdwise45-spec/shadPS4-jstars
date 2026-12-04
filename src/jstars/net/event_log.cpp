// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "event_log.h"

#include <cmath>
#include <cstdio>
#include <filesystem>

namespace JStars::Net::Events {

namespace fs = std::filesystem;

namespace {

fs::path U8Path(const std::string& s) {
    return fs::path(std::u8string(s.begin(), s.end()));
}

std::string Escape(const std::string& s) {
    std::string o;
    o.reserve(s.size() + 2);
    for (const char c : s) {
        switch (c) {
        case '"': o += "\\\""; break;
        case '\\': o += "\\\\"; break;
        case '\n': o += "\\n"; break;
        case '\r': o += "\\r"; break;
        case '\t': o += "\\t"; break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) {
                char b[8];
                std::snprintf(b, sizeof b, "\\u%04x", unsigned(static_cast<unsigned char>(c)));
                o += b;
            } else {
                o += c;
            }
        }
    }
    return o;
}

} // namespace

void Json::Key(const char* k) {
    if (!first_) {
        s_ += ',';
    }
    first_ = false;
    s_ += '"';
    s_ += k;
    s_ += "\":";
}

Json& Json::Str(const char* k, const std::string& v) {
    Key(k);
    s_ += '"';
    s_ += Escape(v.size() > 600 ? v.substr(0, 600) : v);
    s_ += '"';
    return *this;
}

Json& Json::Int(const char* k, long long v) {
    Key(k);
    s_ += std::to_string(v);
    return *this;
}

Json& Json::Num(const char* k, double v, int decimals) {
    Key(k);
    if (!std::isfinite(v)) {
        s_ += "null";
        return *this;
    }
    char b[48];
    std::snprintf(b, sizeof b, "%.*f", decimals < 0 ? 0 : decimals > 6 ? 6 : decimals, v);
    s_ += b;
    return *this;
}

Json& Json::Bool(const char* k, bool v) {
    Key(k);
    s_ += v ? "true" : "false";
    return *this;
}

Json& Json::Hex(const char* k, unsigned long long v) {
    char b[24];
    std::snprintf(b, sizeof b, "0x%016llx", v);
    return Str(k, b);
}

bool Log::Open(const std::string& dir, const Options& o, std::string* err) {
    std::lock_guard lk(m_);
    if (out_.is_open()) {
        return true;
    }
    opt_ = o;
    if (opt_.max_file_bytes < 4096) {
        opt_.max_file_bytes = 4096;
    }
    dir_ = dir;
    std::error_code ec;
    fs::create_directories(U8Path(dir), ec);
    path_ = dir + "/" + kFileName;
    bytes_ = fs::exists(U8Path(path_), ec) ? uint64_t(fs::file_size(U8Path(path_), ec)) : 0;
    if (ec) {
        bytes_ = 0;
    }
    out_.open(U8Path(path_), std::ios::binary | std::ios::app);
    if (!out_) {
        if (err != nullptr) {
            *err = "cannot create the event log in the session folder";
        }
        return false;
    }
    return true;
}

bool Log::IsOpen() const {
    std::lock_guard lk(m_);
    return out_.is_open();
}

void Log::Rotate() {
    out_.close();
    std::error_code ec;
    const fs::path old = U8Path(dir_ + "/" + kRotatedName);
    fs::remove(old, ec);
    fs::rename(U8Path(path_), old, ec);
    out_.open(U8Path(path_), std::ios::binary | std::ios::trunc);
    bytes_ = 0;
    ++rotations_;
}

void Log::Write(int64_t now_ms, int32_t frame, const char* ev, const Json& j, bool flush) {
    std::lock_guard lk(m_);
    if (!out_.is_open()) {
        return;
    }
    std::string fields = j.Done(); // "{...}"
    std::string line = "{\"t_ms\":" + std::to_string(now_ms) + ",\"f\":" + std::to_string(frame) + ",\"ev\":\"" +
                       Escape(ev) + "\"";
    if (fields.size() > 2) {
        line += ',';
        line.append(fields, 1, fields.size() - 1);
    } else {
        line += '}';
    }
    line += '\n';
    if (bytes_ + line.size() > opt_.max_file_bytes) {
        Rotate();
        if (!out_.is_open()) {
            return;
        }
    }
    out_.write(line.data(), std::streamsize(line.size()));
    bytes_ += line.size();
    ++lines_;
    if (flush || now_ms - last_flush_ms_ >= 1000) {
        out_.flush();
        last_flush_ms_ = now_ms;
    }
}

void Log::Flush() {
    std::lock_guard lk(m_);
    if (out_.is_open()) {
        out_.flush();
    }
}

void Log::Close() {
    std::lock_guard lk(m_);
    if (out_.is_open()) {
        out_.flush();
        out_.close();
    }
}

uint64_t Log::Bytes() const {
    std::lock_guard lk(m_);
    return bytes_;
}
uint64_t Log::Lines() const {
    std::lock_guard lk(m_);
    return lines_;
}
uint32_t Log::Rotations() const {
    std::lock_guard lk(m_);
    return rotations_;
}
std::string Log::Path() const {
    std::lock_guard lk(m_);
    return path_;
}

void LinkMeter::AddRtt(double ms) {
    if (!(ms > 0) || !std::isfinite(ms)) {
        return;
    }
    if (last_ >= 0) {
        jitter_ += (std::fabs(ms - last_) - jitter_) / 16.0;
    }
    last_ = ms;
}

double LinkMeter::Window(uint64_t sent_total, uint64_t received_total, uint64_t* sent_delta,
                         uint64_t* received_delta) {
    const uint64_t ds = have_ && sent_total >= sent_ ? sent_total - sent_ : 0;
    const uint64_t dr = have_ && received_total >= recv_ ? received_total - recv_ : 0;
    sent_ = sent_total;
    recv_ = received_total;
    have_ = true;
    if (sent_delta != nullptr) {
        *sent_delta = ds;
    }
    if (received_delta != nullptr) {
        *received_delta = dr;
    }
    if (ds < 10 || dr >= ds) {
        return 0.0;
    }
    return double(ds - dr) / double(ds);
}

double HitchMeter::OnBoundary(int64_t now_us, int64_t held_us) {
    double result = -1;
    if (last_us_ >= 0 && now_us >= last_us_) {
        const double gap = double(now_us - last_us_ - (held_us > 0 ? held_us : 0)) / 1000.0;
        last_gap_ms_ = gap;
        if (gap > threshold_ms_) {
            ++hitches_;
            worst_ms_ = gap > worst_ms_ ? gap : worst_ms_;
            result = gap;
        }
    }
    last_us_ = now_us;
    return result;
}

} // namespace JStars::Net::Events
