// SPDX-FileCopyrightText: Copyright 2026 jamesdwise45-spec
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Host test of src/jstars/online/online_code.h: the Join with Code format. Round trips, the lenient reading, and that every single wrong
// symbol and every swap of two neighbouring symbols is refused (CRC-10), the server and host hints, the 8-symbol server invite code. No game.
#include "../online_code.h"
#include <cstdio>
#include <string>
static int fails = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)
using namespace jocode;

int main()
{
    const std::string srv = "play.example.org";
    // round trips over the whole id range
    const uint64_t ids[] = { 1, 2, 31, 32, 1000, 65535, 123456, 1u << 24, kRoomMax };
    for (uint64_t id : ids) {
        const std::string c = encode(srv, id, "Alice");
        CHECK(c.size() == 9);
        const Decoded d = decode(c, srv);
        CHECK(d.kind == Kind::Room && d.room == id && host_matches(d, "alice") && host_matches(d, "ALICE"));
        CHECK(decode(pretty(c), srv).room == id);                        // "ABC-DEF-GHJ"
        std::string low; for (char ch : pretty(c)) low += (char)((ch >= 'A' && ch <= 'Z') ? ch - 'A' + 'a' : ch);
        CHECK(decode(" " + low + " ", srv).room == id);                    // case, spaces
    }
    CHECK(pretty("ABCDEFGHJ") == "ABC-DEF-GHJ" && pretty("ABC") == "ABC");
    // no code
    CHECK(encode("", 5, "A").empty() && encode(srv, 0, "A").empty() && encode(srv, kRoomMax + 1, "A").empty() && encode(srv, 5, "").empty());
    // O, I, L read as 0, 1, 1 (a code holding 0 and 1 is typed with the letters)
    {
        std::string c; uint64_t id = 1;
        for (; id < 5000; id++) { c = encode(srv, id, "Bob"); if (c.find('0') != std::string::npos && c.find('1') != std::string::npos) break; }
        std::string t = c; for (char& ch : t) { if (ch == '0') ch = 'O'; else if (ch == '1') ch = 'l'; }
        CHECK(decode(t, srv).kind == Kind::Room && decode(t, srv).room == id);
    }
    CHECK(decode("ABC-DEF-GHU", srv).kind == Kind::BadChar && decode("ABC#DEFGH", srv).kind == Kind::BadChar);
    CHECK(decode("", srv).kind == Kind::Empty && decode(" - ", srv).kind == Kind::Empty);
    CHECK(decode("ABCDEFG", srv).kind == Kind::BadLength && decode("ABCDEFGHJK", srv).kind == Kind::BadLength);
    CHECK(decode("ABCD-EFGH", srv).kind == Kind::ServerInvite && decode("abcd efgh", srv).code == "ABCDEFGH");
    CHECK(decode("ABCDEFGH", srv).kind == Kind::ServerInvite && decode("abcd efgh", srv).kind == Kind::ServerInvite);
    // one of ours with a character dropped, typed in our 3-3-3 grouping: "a character is missing", never sent to the server as an invite
    {
        const std::string c = pretty(encode(srv, 4242, "Alice"));   // "ABC-DEF-GHJ"
        for (size_t i = 0; i < c.size(); i++) {
            if (c[i] == '-') continue;
            const std::string t = c.substr(0, i) + c.substr(i + 1);   // 3-3-2, 3-2-3 or 2-3-3
            CHECK(decode(t, srv).kind == Kind::MissingChar);
        }
        CHECK(decode("ABC-DEF-GH", srv).kind == Kind::MissingChar && decode("AB CDE FGH", srv).kind == Kind::MissingChar && decode("ABCDE-FGH", srv).kind == Kind::MissingChar);
        CHECK(std::string(kind_text(Kind::MissingChar)).find("missing") != std::string::npos);
    }
    // every single wrong symbol and every neighbour swap is a typo (exhaustive over the symbols, for many codes)
    long tried = 0, caught = 0;
    for (uint64_t id = 1; id < 3000000; id += 7919) {
        const std::string c = encode(srv, id, "Player" + std::to_string(id % 97));
        for (int i = 0; i < 9; i++) {
            for (const char* a = kAlphabet; *a; a++) {
                if (*a == c[i]) continue;
                std::string t = c; t[i] = *a; tried++;
                caught += decode(t, srv).kind == Kind::Typo ? 1 : 0;
            }
            if (i < 8 && c[i] != c[i + 1]) { std::string t = c; std::swap(t[i], t[i + 1]); tried++; caught += decode(t, srv).kind == Kind::Typo ? 1 : 0; }
        }
    }
    CHECK(tried > 100000 && caught == tried);
    std::printf("online_code_test: %ld single-symbol and swap errors, %ld refused as typos\n", tried, caught);
    // the server hint: another server says so (when the CRC holds), "" skips the check; default port and case do not matter
    {
        const std::string c = encode(srv, 4242, "Alice");
        CHECK(decode(c, "PLAY.example.org:36100").kind == Kind::Room);
        int other = 0, wrong = 0;
        for (int k = 0; k < 64; k++) { const Kind kd = decode(c, "server" + std::to_string(k) + ".net").kind; other++; wrong += kd == Kind::WrongServer ? 1 : 0; }
        CHECK(wrong >= 50 && wrong < other);   // 5 bits: about 31 of 32 other servers are told apart
        CHECK(decode(c, "").kind == Kind::Room && decode(c, "").room == 4242);
        // the host hint: a reused room id with another owner is caught 15 times in 16
        int caught_owner = 0;
        for (int k = 0; k < 160; k++) caught_owner += host_matches(decode(c, srv), "Other" + std::to_string(k)) ? 0 : 1;
        CHECK(caught_owner >= 130 && caught_owner < 160);
    }
    // a later format (format bit 1) is not read as a room
    {
        const uint64_t payload = (1ull << 34) | (5ull << 9);
        const uint64_t word = payload << 10 | crc10(payload, 35);
        std::string s; for (int i = 8; i >= 0; i--) s += kAlphabet[(word >> (5 * i)) & 31u];
        CHECK(decode(s, srv).kind == Kind::NewerFormat);
        const uint64_t zero = 0; std::string z; const uint64_t wz = zero << 10 | crc10(zero, 35);
        for (int i = 8; i >= 0; i--) z += kAlphabet[(wz >> (5 * i)) & 31u];
        CHECK(decode(z, srv).kind == Kind::BadRoom);   // "000000000"
    }
    CHECK(std::string(kind_text(Kind::Typo)).find("typo") != std::string::npos);
    if (fails) { std::printf("%d failure(s)\n", fails); return 1; }
    std::printf("online_code_test: all passed\n");
    return 0;
}
