// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// Loader for the JSON region list (see RegionSet::ParseJson). A small self-contained JSON reader:
// the snapshot code stays free of fork dependencies so the host tests build alone.

#include <cctype>
#include <charconv>
#include <map>
#include <memory>
#include <vector>
#include "jstars/snapshot/region_set.h"

namespace JStars::Snapshot {

namespace {

struct Value {
    enum class Type { Null, Bool, Number, String, Array, Object } type = Type::Null;
    bool boolean = false;
    std::string text; // String, or the raw text of a Number
    std::vector<Value> items;
    std::vector<std::pair<std::string, Value>> members;

    const Value* Get(std::string_view key) const {
        for (const auto& [k, v] : members) {
            if (k == key) {
                return &v;
            }
        }
        return nullptr;
    }
};

class Reader {
public:
    explicit Reader(std::string_view t) : s(t) {}

    bool Parse(Value* out, std::string* err) {
        if (!ParseValue(out, 0)) {
            *err = "json: " + error + " at offset " + std::to_string(pos);
            return false;
        }
        Skip();
        if (pos != s.size()) {
            *err = "json: trailing data at offset " + std::to_string(pos);
            return false;
        }
        return true;
    }

private:
    void Skip() {
        while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\n' || s[pos] == '\r')) {
            ++pos;
        }
    }
    bool Fail(const char* what) {
        error = what;
        return false;
    }
    bool ParseString(std::string* out) {
        if (pos >= s.size() || s[pos] != '"') {
            return Fail("expected string");
        }
        ++pos;
        while (pos < s.size() && s[pos] != '"') {
            char c = s[pos++];
            if (c == '\\') {
                if (pos >= s.size()) {
                    return Fail("bad escape");
                }
                const char e = s[pos++];
                switch (e) {
                case 'n': c = '\n'; break;
                case 't': c = '\t'; break;
                case 'r': c = '\r'; break;
                case 'b': c = '\b'; break;
                case 'f': c = '\f'; break;
                case 'u':
                    if (pos + 4 > s.size()) {
                        return Fail("bad \\u escape");
                    }
                    pos += 4;
                    c = '?'; // names and notes only: non-ASCII is not needed
                    break;
                default: c = e; break;
                }
            }
            out->push_back(c);
        }
        if (pos >= s.size()) {
            return Fail("unterminated string");
        }
        ++pos;
        return true;
    }
    bool ParseValue(Value* v, int depth) {
        if (depth > 32) {
            return Fail("nesting too deep");
        }
        Skip();
        if (pos >= s.size()) {
            return Fail("unexpected end");
        }
        const char c = s[pos];
        if (c == '{') {
            v->type = Value::Type::Object;
            ++pos;
            Skip();
            if (pos < s.size() && s[pos] == '}') {
                ++pos;
                return true;
            }
            for (;;) {
                Skip();
                std::string key;
                if (!ParseString(&key)) {
                    return false;
                }
                Skip();
                if (pos >= s.size() || s[pos] != ':') {
                    return Fail("expected ':'");
                }
                ++pos;
                Value item;
                if (!ParseValue(&item, depth + 1)) {
                    return false;
                }
                v->members.emplace_back(std::move(key), std::move(item));
                Skip();
                if (pos < s.size() && s[pos] == ',') {
                    ++pos;
                    continue;
                }
                if (pos < s.size() && s[pos] == '}') {
                    ++pos;
                    return true;
                }
                return Fail("expected ',' or '}'");
            }
        }
        if (c == '[') {
            v->type = Value::Type::Array;
            ++pos;
            Skip();
            if (pos < s.size() && s[pos] == ']') {
                ++pos;
                return true;
            }
            for (;;) {
                Value item;
                if (!ParseValue(&item, depth + 1)) {
                    return false;
                }
                v->items.push_back(std::move(item));
                Skip();
                if (pos < s.size() && s[pos] == ',') {
                    ++pos;
                    continue;
                }
                if (pos < s.size() && s[pos] == ']') {
                    ++pos;
                    return true;
                }
                return Fail("expected ',' or ']'");
            }
        }
        if (c == '"') {
            v->type = Value::Type::String;
            return ParseString(&v->text);
        }
        if (s.compare(pos, 4, "true") == 0 || s.compare(pos, 5, "false") == 0) {
            v->type = Value::Type::Bool;
            v->boolean = s[pos] == 't';
            pos += v->boolean ? 4 : 5;
            return true;
        }
        if (s.compare(pos, 4, "null") == 0) {
            pos += 4;
            return true;
        }
        const size_t start = pos;
        while (pos < s.size() && (std::isdigit(static_cast<unsigned char>(s[pos])) || s[pos] == '-' ||
                                  s[pos] == '+' || s[pos] == '.' || s[pos] == 'e' || s[pos] == 'E')) {
            ++pos;
        }
        if (pos == start) {
            return Fail("unexpected character");
        }
        v->type = Value::Type::Number;
        v->text = std::string(s.substr(start, pos - start));
        return true;
    }

    std::string_view s;
    size_t pos = 0;
    std::string error;
};

bool ToU64(const Value* v, u64* out) {
    if (!v || (v->type != Value::Type::Number && v->type != Value::Type::String)) {
        return false;
    }
    std::string_view t = v->text;
    int base = 10;
    if (t.size() > 2 && t[0] == '0' && (t[1] == 'x' || t[1] == 'X')) {
        t.remove_prefix(2);
        base = 16;
    }
    if (t.empty()) {
        return false;
    }
    auto [p, ec] = std::from_chars(t.data(), t.data() + t.size(), *out, base);
    return ec == std::errc() && p == t.data() + t.size();
}

} // namespace

bool RegionSet::ParseJson(std::string_view text, std::string* error, Resolver resolver,
                          void* resolver_ctx) {
    std::string local;
    std::string* err = error ? error : &local;
    Value root;
    if (!Reader(text).Parse(&root, err)) {
        return false;
    }
    if (root.type != Value::Type::Object) {
        *err = "json: top level must be an object";
        return false;
    }
    u64 v = 0;
    if (ToU64(root.Get("version"), &v)) {
        version = static_cast<u32>(v);
    }
    const Value* regs = root.Get("regions");
    if (!regs || regs->type != Value::Type::Array) {
        *err = "json: \"regions\" array missing";
        return false;
    }
    for (size_t i = 0; i < regs->items.size(); ++i) {
        const Value& r = regs->items[i];
        const auto fail = [&](const std::string& what) {
            *err = "regions[" + std::to_string(i) + "]: " + what;
            return false;
        };
        const Value* name = r.Get("name");
        if (!name || name->type != Value::Type::String) {
            return fail("name missing");
        }
        u64 addr = 0, size = 0;
        if (r.Get("addr")) {
            if (!ToU64(r.Get("addr"), &addr) || !ToU64(r.Get("size"), &size)) {
                return fail("bad addr/size");
            }
        } else {
            const Value* kind = r.Get("kind");
            std::string_view k;
            if (kind && kind->type == Value::Type::String) {
                k = kind->text;
            }
            if (u64 hint = 0; ToU64(r.Get("size"), &hint)) {
                size = hint; // optional size for the resolver (e.g. a pointer-chain region)
            }
            if (!resolver || !resolver(resolver_ctx, name->text, k, &addr, &size)) {
                return fail("unresolved region (kind \"" + std::string(k) + "\")");
            }
            if (size == 0) {
                continue; // resolved to nothing here (the resolver added any regions itself)
            }
        }
        const int idx = Add(name->text, reinterpret_cast<void*>(addr), size);
        if (idx < 0) {
            return fail("empty region");
        }
        if (const Value* ex = r.Get("exclude"); ex && ex->type == Value::Type::Array) {
            for (const Value& e : ex->items) {
                u64 off = 0, len = 0;
                if (!ToU64(e.Get("offset"), &off) || !ToU64(e.Get("size"), &len) ||
                    Exclude(idx, off, len) != Status::Ok) {
                    return fail("bad exclude");
                }
            }
        }
    }
    if (const Value* ex = root.Get("exclude"); ex && ex->type == Value::Type::Array) {
        for (size_t i = 0; i < ex->items.size(); ++i) {
            u64 addr = 0, len = 0;
            const Value& e = ex->items[i];
            const Value* kind = e.Get("kind");
            if (!e.Get("addr") && kind && kind->type == Value::Type::String) {
                // Run-time address (e.g. an eboot-relative word): resolved like a region entry.
                const Value* name = e.Get("name");
                if (u64 hint = 0; ToU64(e.Get("size"), &hint)) {
                    len = hint;
                }
                const std::string_view n =
                    name && name->type == Value::Type::String ? std::string_view(name->text)
                                                              : std::string_view("exclude");
                if (!resolver || !resolver(resolver_ctx, n, kind->text, &addr, &len)) {
                    *err = "exclude[" + std::to_string(i) + "]: unresolved (kind \"" + kind->text +
                           "\")";
                    return false;
                }
                if (len != 0) {
                    ExcludeRange(reinterpret_cast<const void*>(addr), len);
                }
                continue;
            }
            if (!ToU64(e.Get("addr"), &addr) || !ToU64(e.Get("size"), &len)) {
                *err = "exclude[" + std::to_string(i) + "]: bad addr/size";
                return false;
            }
            ExcludeRange(reinterpret_cast<const void*>(addr), len);
        }
    }
    return true;
}

} // namespace JStars::Snapshot
