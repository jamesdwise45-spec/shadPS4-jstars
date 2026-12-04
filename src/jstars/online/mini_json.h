// SPDX-FileCopyrightText: Copyright 2026 jamesdwise45-spec
// SPDX-License-Identifier: GPL-2.0-or-later
//
// mini_json.h -- a small JSON value, reader and writer for the online lobby's pure code (the host tests compile with only
// src/ on the include path, so nlohmann is not available there). Objects keep insertion order. Numbers are doubles.
// Strings are UTF-8; \uXXXX escapes (with surrogate pairs) are decoded. Depth is capped (kMaxDepth) against hostile input.
#ifndef JSTARS_ONLINE_MINI_JSON_H
#define JSTARS_ONLINE_MINI_JSON_H

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

namespace JStars::Online::Json {

struct Value {
    enum class Type : uint8_t { Null, Bool, Number, String, Array, Object };
    Type type = Type::Null;
    bool b = false;
    double num = 0;
    std::string str;
    std::vector<Value> arr;
    std::vector<std::pair<std::string, Value>> obj;

    static Value null() { return {}; }
    static Value boolean(bool v) { Value x; x.type = Type::Bool; x.b = v; return x; }
    static Value number(double v) { Value x; x.type = Type::Number; x.num = v; return x; }
    static Value string(std::string v) { Value x; x.type = Type::String; x.str = std::move(v); return x; }
    static Value array() { Value x; x.type = Type::Array; return x; }
    static Value object() { Value x; x.type = Type::Object; return x; }

    bool is_null() const { return type == Type::Null; }
    bool is_object() const { return type == Type::Object; }
    bool is_array() const { return type == Type::Array; }
    bool is_string() const { return type == Type::String; }
    bool is_number() const { return type == Type::Number; }
    bool is_bool() const { return type == Type::Bool; }

    const Value* find(const std::string& k) const
    {
        if (type != Type::Object) return nullptr;
        for (const auto& kv : obj) if (kv.first == k) return &kv.second;
        return nullptr;
    }
    std::string get_str(const std::string& k, const std::string& def = {}) const
    {
        const Value* v = find(k);
        return v && v->is_string() ? v->str : def;
    }
    double get_num(const std::string& k, double def = 0) const
    {
        const Value* v = find(k);
        return v && v->is_number() ? v->num : def;
    }
    bool get_bool(const std::string& k, bool def = false) const
    {
        const Value* v = find(k);
        return v && v->is_bool() ? v->b : def;
    }
    Value& set(const std::string& k, Value v)
    {
        if (type != Type::Object) { *this = object(); }
        for (auto& kv : obj) if (kv.first == k) { kv.second = std::move(v); return kv.second; }
        obj.emplace_back(k, std::move(v));
        return obj.back().second;
    }
    // Appends without looking for an earlier key (the parser: set() would scan every key, O(n^2) on a long object).
    // With a repeated key the first one is what find() returns.
    Value& add(std::string k, Value v)
    {
        if (type != Type::Object) { *this = object(); }
        obj.emplace_back(std::move(k), std::move(v));
        return obj.back().second;
    }
    Value& push(Value v)
    {
        if (type != Type::Array) { *this = array(); }
        arr.push_back(std::move(v));
        return arr.back();
    }
};

inline constexpr int kMaxDepth = 32;

namespace detail {
struct Reader {
    const char* p;
    const char* e;
    bool ok = true;
    void ws() { while (p < e && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) ++p; }
    bool lit(const char* s)
    {
        const char* q = p;
        for (; *s; ++s, ++q) if (q >= e || *q != *s) return false;
        p = q;
        return true;
    }
    static void put_utf8(std::string& out, uint32_t cp)
    {
        if (cp < 0x80) out += static_cast<char>(cp);
        else if (cp < 0x800) { out += static_cast<char>(0xC0 | (cp >> 6)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
        else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12)); out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18)); out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }
    bool hex4(uint32_t& v)
    {
        if (e - p < 4) return false;
        v = 0;
        for (int i = 0; i < 4; i++, p++) {
            const char c = *p;
            v <<= 4;
            if (c >= '0' && c <= '9') v |= c - '0';
            else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
            else return false;
        }
        return true;
    }
    bool str(std::string& out)
    {
        if (p >= e || *p != '"') return false;
        ++p;
        while (p < e && *p != '"') {
            const unsigned char c = static_cast<unsigned char>(*p);
            if (c < 0x20) return false;
            if (c != '\\') { out += *p++; continue; }
            if (++p >= e) return false;
            const char x = *p++;
            switch (x) {
            case '"': out += '"'; break;
            case '\\': out += '\\'; break;
            case '/': out += '/'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            case 't': out += '\t'; break;
            case 'u': {
                uint32_t cp;
                if (!hex4(cp)) return false;
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    uint32_t lo;
                    if (e - p < 6 || p[0] != '\\' || p[1] != 'u') return false;
                    p += 2;
                    if (!hex4(lo) || lo < 0xDC00 || lo > 0xDFFF) return false;
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                    return false;
                }
                put_utf8(out, cp);
                break;
            }
            default: return false;
            }
        }
        if (p >= e) return false;
        ++p;
        return true;
    }
    bool num(double& out)
    {
        const char* s = p;
        if (p < e && *p == '-') ++p;
        if (p >= e || *p < '0' || *p > '9') return false;
        while (p < e && ((*p >= '0' && *p <= '9') || *p == '.' || *p == 'e' || *p == 'E' || *p == '+' || *p == '-')) ++p;
        std::string t(s, p);
        char* end = nullptr;
        out = std::strtod(t.c_str(), &end);
        return end && *end == '\0';
    }
    bool value(Value& v, int depth)
    {
        if (depth > kMaxDepth) return false;
        ws();
        if (p >= e) return false;
        switch (*p) {
        case 'n': if (!lit("null")) return false; v = Value::null(); return true;
        case 't': if (!lit("true")) return false; v = Value::boolean(true); return true;
        case 'f': if (!lit("false")) return false; v = Value::boolean(false); return true;
        case '"': { v = Value::string({}); return str(v.str); }
        case '[': {
            ++p; v = Value::array(); ws();
            if (p < e && *p == ']') { ++p; return true; }
            for (;;) {
                Value x;
                if (!value(x, depth + 1)) return false;
                v.arr.push_back(std::move(x));
                ws();
                if (p < e && *p == ',') { ++p; continue; }
                if (p < e && *p == ']') { ++p; return true; }
                return false;
            }
        }
        case '{': {
            ++p; v = Value::object(); ws();
            if (p < e && *p == '}') { ++p; return true; }
            for (;;) {
                ws();
                std::string k;
                if (!str(k)) return false;
                ws();
                if (p >= e || *p != ':') return false;
                ++p;
                Value x;
                if (!value(x, depth + 1)) return false;
                v.add(std::move(k), std::move(x));
                ws();
                if (p < e && *p == ',') { ++p; continue; }
                if (p < e && *p == '}') { ++p; return true; }
                return false;
            }
        }
        default: { double d; if (!num(d)) return false; v = Value::number(d); return true; }
        }
    }
};

inline void write_str(std::string& out, const std::string& s)
{
    out += '"';
    for (unsigned char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) { char b[8]; std::snprintf(b, sizeof b, "\\u%04x", c); out += b; }
            else out += static_cast<char>(c);
        }
    }
    out += '"';
}
} // namespace detail

// Parses a whole document (trailing spaces allowed). False on any error (out is then unspecified).
inline bool parse(const std::string& text, Value& out)
{
    detail::Reader r{text.data(), text.data() + text.size()};
    if (!r.value(out, 0)) return false;
    r.ws();
    return r.p == r.e;
}

inline void write(const Value& v, std::string& out)
{
    switch (v.type) {
    case Value::Type::Null: out += "null"; break;
    case Value::Type::Bool: out += v.b ? "true" : "false"; break;
    case Value::Type::Number: {
        char b[32];
        const double d = v.num;
        if (d > -9.0e15 && d < 9.0e15 && d == static_cast<double>(static_cast<long long>(d)))   // range first: the cast
            std::snprintf(b, sizeof b, "%lld", static_cast<long long>(d));
        else std::snprintf(b, sizeof b, "%.17g", d);
        out += b;
        break;
    }
    case Value::Type::String: detail::write_str(out, v.str); break;
    case Value::Type::Array:
        out += '[';
        for (size_t i = 0; i < v.arr.size(); i++) { if (i) out += ','; write(v.arr[i], out); }
        out += ']';
        break;
    case Value::Type::Object:
        out += '{';
        for (size_t i = 0; i < v.obj.size(); i++) {
            if (i) out += ',';
            detail::write_str(out, v.obj[i].first);
            out += ':';
            write(v.obj[i].second, out);
        }
        out += '}';
        break;
    }
}
inline std::string dump(const Value& v) { std::string s; write(v, s); return s; }

} // namespace JStars::Online::Json

#endif
