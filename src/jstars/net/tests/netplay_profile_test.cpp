// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// netplay_profile_test.cpp -- the shipped netplay settings: which defaults apply (tester profile, netplay without a
// profile, offline), explicit variables winning, the built-in fight-state list (no game bytes, same regions as the
// research list), the config text and its refusal wording, the handshake's config text field, the build label.

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <tuple>

#include "jstars/net/fightstate_v102.h"
#include "jstars/net/handshake.h"
#include "jstars/net/netplay_profile.h"
#include "jstars/netcore/tests/check.h"

using namespace JStars::Net;

namespace {

struct FakeEnv {
    std::map<std::string, std::string> v;
    Profile::GetEnvFn Fn() const {
        return [this](const char* n) -> const char* {
            const auto it = v.find(n);
            return it == v.end() ? nullptr : it->second.c_str();
        };
    }
};

std::string Find(const Profile::EnvList& l, const std::string& k) {
    for (const auto& [a, b] : l)
        if (a == k)
            return b;
    return "<unset>";
}

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    const std::string work = argc > 1 && argv[argc - 1][0] != '-' ? argv[argc - 1] : ".";

    // ---- defaults
    {
        FakeEnv e;
        CHECK(Profile::Defaults(e.Fn()).empty(), "offline: nothing set");
        e.v["JSTARS_NETPLAY"] = "0";
        CHECK(Profile::Defaults(e.Fn()).empty(), "JSTARS_NETPLAY=0: nothing set");
        e.v["JSTARS_NETPLAY"] = "bogus";
        CHECK(Profile::Defaults(e.Fn()).empty(), "bad role: nothing set");
        e.v["JSTARS_NETPLAY_PROFILE"] = "tester";
        CHECK(Profile::Defaults(e.Fn()).empty(), "profile without netplay: nothing set");

        FakeEnv n;
        n.v["JSTARS_NETPLAY"] = "host";
        const auto d = Profile::Defaults(n.Fn());
        CHECK(d.size() == 1 && Find(d, "JSTARS_FIGHTSTATE") == Profile::kBuiltinFightState,
              "netplay without profile: only the built-in list (%zu)", d.size());
        n.v["JSTARS_FIGHTSTATE"] = "D:\\x.json";
        CHECK(Profile::Defaults(n.Fn()).empty(), "explicit list wins");

        FakeEnv t;
        t.v["JSTARS_NETPLAY"] = "join:ABCD";
        t.v["JSTARS_NETPLAY_PROFILE"] = "tester";
        const auto td = Profile::Defaults(t.Fn());
        CHECK(Find(td, "JSTARS_NETPLAY_WINDOW") == "8", "tester window");
        CHECK(Find(td, "JSTARS_NETPLAY_DET_TIME") == "1", "tester det time");
        CHECK(Find(td, "JSTARS_NETPLAY_LOAD_SYNC") == "1", "tester load sync");
        CHECK(Find(td, "JSTARS_NETPLAY_EPOCH") == std::to_string(Profile::kTesterEpochS), "tester epoch");
        CHECK(Find(td, "JSTARS_NETPLAY_RESIM_SETTLE") == "1" && Find(td, "JSTARS_NETPLAY_RESIM_GPU") == "1",
              "tester resim settle + GPU journal");
        CHECK(Find(td, "JSTARS_FIGHTSTATE") == Profile::kBuiltinFightState, "tester list");
        CHECK(Find(td, "JSTARS_NETPLAY_END_EXIT_S") == "8", "tester close after end");
        CHECK(Find(td, "JSTARS_NETPLAY_DET_VOICE") == "1", "tester voice-line agreement");
        CHECK(Find(td, "JSTARS_NETPLAY_DET_AUDIO") == "0", "tester frame-paced audio off");
        CHECK(Find(td, "JSTARS_REPLAY_RECORD") == "1", "tester session replay recorded");
        CHECK(Find(td, "JSTARS_CPU_MATH_DET") == "1", "tester canonical CPU maths (AMD and Intel agree)");
        CHECK(Find(td, "JSTARS_NETPLAY_PROFILE") == "<unset>", "profile var itself not re-set");
        CHECK(Find(td, "JSTARS_NETPLAY_DESYNC_ITEMS") == "180", "tester desync item ring");
        // solo screen: the profile is the one source; on for linked tester sessions, ME from the role, the
        // launcher's own values win
        CHECK(Profile::Tester().native_screen, "solo screen on in the tester profile");
        CHECK(Find(td, "JSTARS_NETPLAY_NATIVE_SCREEN") == "1", "tester solo screen");
        CHECK(Find(td, "JSTARS_NETPLAY_NATIVE_ME") == "1", "joiner draws player 1");
        CHECK(Find(td, "JSTARS_NETPLAY_NATIVE_ONLINE") == "<unset>", "the parked takeover stays off");
        {
            FakeEnv h = t;
            h.v["JSTARS_NETPLAY"] = "host:31500";
            CHECK(Find(Profile::Defaults(h.Fn()), "JSTARS_NETPLAY_NATIVE_ME") == "0", "host draws player 0");
            h.v["JSTARS_NETPLAY_NATIVE_SCREEN"] = "0";
            h.v["JSTARS_NETPLAY_NATIVE_ME"] = "alt";
            const auto hd = Profile::Defaults(h.Fn());
            CHECK(Find(hd, "JSTARS_NETPLAY_NATIVE_SCREEN") == "<unset>" &&
                      Find(hd, "JSTARS_NETPLAY_NATIVE_ME") == "<unset>",
                  "explicit screen / ME values pass through");
        }
        {
            FakeEnv np;
            np.v["JSTARS_NETPLAY"] = "host";
            CHECK(Find(Profile::Defaults(np.Fn()), "JSTARS_NETPLAY_NATIVE_SCREEN") == "<unset>",
                  "no solo screen default without the tester profile");
        }
        {
            // the accessors the solo screen calls
            FakeEnv off_line, host, join, joinme, joinalt;
            off_line.v["JSTARS_NETPLAY_NATIVE_SCREEN"] = "1";
            host.v["JSTARS_NETPLAY"] = "host";
            host.v["JSTARS_NETPLAY_NATIVE_SCREEN"] = "1";
            join = host;
            join.v["JSTARS_NETPLAY"] = "join:ABCD";
            joinme = join;
            joinme.v["JSTARS_NETPLAY_NATIVE_ME"] = "0";
            joinalt = join;
            joinalt.v["JSTARS_NETPLAY_NATIVE_ME"] = "alt";
            CHECK(!Profile::SoloScreen(off_line.Fn()) && Profile::SoloScreenPlayer(off_line.Fn()) == -1,
                  "offline: never");
            CHECK(Profile::SoloScreen(host.Fn()) && Profile::SoloScreenPlayer(host.Fn()) == 0, "host: player 0");
            CHECK(Profile::SoloScreen(join.Fn()) && Profile::SoloScreenPlayer(join.Fn()) == 1, "joiner: player 1");
            CHECK(Profile::SoloScreenPlayer(joinme.Fn()) == 0 && Profile::SoloScreenPlayer(joinalt.Fn()) == 1,
                  "ME overrides the role; anything else falls back to the role");
            FakeEnv rep;
            rep.v["JSTARS_NETPLAY"] = "replay";
            rep.v["JSTARS_NETPLAY_NATIVE_SCREEN"] = "1";
            CHECK(Profile::SoloScreen(rep.Fn()) && Profile::SoloScreenPlayer(rep.Fn()) == 0, "replay player: 0");
            FakeEnv hoff = host;
            hoff.v["JSTARS_NETPLAY_NATIVE_SCREEN"] = "0";
            CHECK(!Profile::SoloScreen(hoff.Fn()), "screen off");
            CHECK(!Profile::SoloScreen(Profile::GetEnvFn{}), "no env fn");
            CHECK(Profile::SoloSession("host") && Profile::SoloSession("join:X") && Profile::SoloSession("replay") &&
                      !Profile::SoloSession(nullptr) && !Profile::SoloSession("") && !Profile::SoloSession("0"),
                  "session roles (offline-test only outside them)");
        }
        {
            // the handshake text: screen in, ME out
            FakeEnv on, off, me0, me1;
            for (FakeEnv* e2 : {&on, &off, &me0, &me1})
                e2->v["JSTARS_NETPLAY"] = "host";
            on.v["JSTARS_NETPLAY_NATIVE_SCREEN"] = "1";
            me0 = on;
            me1 = on;
            me0.v["JSTARS_NETPLAY_NATIVE_ME"] = "0";
            me1.v["JSTARS_NETPLAY_NATIVE_ME"] = "1";
            const auto txt = [](const FakeEnv& x) { return Profile::ConfigText(x.Fn(), "base", "dev-x", "builtin"); };
            CHECK(txt(on).find("screen=1") != std::string::npos, "screen on in the text: %s", txt(on).c_str());
            CHECK(txt(off).find("screen") == std::string::npos, "screen off: no word (other texts unchanged)");
            CHECK(txt(on) != txt(off), "a PC with the screen and one without never link");
            CHECK(txt(me0) == txt(me1), "ME never in the text");
        }
        FakeEnv plain;
        plain.v["JSTARS_NETPLAY"] = "host";
        CHECK(Find(Profile::Defaults(plain.Fn()), "JSTARS_NETPLAY_DESYNC_ITEMS") == "<unset>",
              "no item ring without the tester profile");
        // session diagnostics (launcher, every game start)
        const auto se = Profile::TesterSessionEnv(true);
        CHECK(Find(se, "JSTARS_PERF_THREADS_S") == "10" && Find(se, "JSTARS_CRASH_REPORT") == "1",
              "session diagnostics with a perf file");
        const auto se0 = Profile::TesterSessionEnv(false);
        CHECK(Find(se0, "JSTARS_PERF_THREADS_S") == "<unset>" && Find(se0, "JSTARS_CRASH_REPORT") == "1",
              "no thread sampling without a perf file");
        CHECK(Profile::Defaults(e.Fn()).empty(), "offline ApplyDefaults still sets nothing");
        t.v["JSTARS_NETPLAY_WINDOW"] = "4";
        t.v["JSTARS_NETPLAY_DET_TIME"] = "0";
        const auto td2 = Profile::Defaults(t.Fn());
        CHECK(Find(td2, "JSTARS_NETPLAY_WINDOW") == "<unset>" && Find(td2, "JSTARS_NETPLAY_DET_TIME") == "<unset>",
              "explicit variables win over the profile");
        CHECK(td2.size() == td.size() - 2, "the others still defaulted");

        const auto env = Profile::TesterEnv();
        CHECK(!env.empty() && env[0].first == "JSTARS_NETPLAY_PROFILE" && env[0].second == "tester",
              "launcher env starts with the profile");
        for (const auto& [k, v] : env)
            CHECK(!v.empty() && k.rfind("JSTARS_", 0) == 0, "launcher env %s", k.c_str());
        CHECK(Profile::NetplayRole("host") && Profile::NetplayRole("host:31500") && Profile::NetplayRole("join:x") &&
                  !Profile::NetplayRole("join:") && !Profile::NetplayRole("") && !Profile::NetplayRole(nullptr),
              "roles");
    }

    // ---- pad users: a netplay role always has player 2 (the other PC), physical pads or not; offline is stock
    {
        bool wp = true;
        CHECK(Profile::PadUsers(nullptr, nullptr, &wp) == 1 && !wp, "offline: one user, stock");
        CHECK(Profile::PadUsers("", "", &wp) == 1 && !wp, "empty: stock");
        CHECK(Profile::PadUsers(nullptr, "2", &wp) == 2 && !wp, "offline test switch: only without pads (stock)");
        CHECK(Profile::PadUsers("0", nullptr, &wp) == 1 && !wp, "JSTARS_NETPLAY=0: stock");
        for (const char* role : {"host", "host:31500", "join:ABCD-1234", "join:lobby", "join:@C:/x/code.txt"}) {
            wp = false;
            CHECK(Profile::PadUsers(role, nullptr, &wp) == 2 && wp, "%s: user 2 with pads plugged in", role);
            CHECK(Profile::PadUsers(role, "1", &wp) == 2, "%s: never fewer than 2", role);
            CHECK(Profile::PadUsers(role, "3", &wp) == 3, "%s: a pad script may ask for more", role);
        }
        CHECK(Profile::PadUsers("replay", "2", &wp) == 2 && wp, "replay: the recording's users, with pads too");
        CHECK(Profile::PadUsers("replay", nullptr, &wp) == 1 && wp, "replay without users: 1");
        CHECK(Profile::PadUsers(nullptr, "9", &wp) == 4 && Profile::PadUsers(nullptr, "x", &wp) == 1 &&
                  Profile::PadUsers(nullptr, "-3", &wp) == 1,
              "JSTARS_PAD_USERS clamped to 1..4");
        CHECK(Profile::PadUsers("join:", nullptr, &wp) == 1 && !wp, "a bad role is not a role");
    }

    // ---- fight-state list
    {
        std::string text, label, err;
        CHECK(Profile::LoadFightStateList("builtin:v102", text, label, err), "builtin loads: %s", err.c_str());
        CHECK(label.rfind("builtin-v102-", 0) == 0 && label.size() == 21, "builtin label %s", label.c_str());
        std::string t2, l2;
        CHECK(Profile::LoadFightStateList("builtin", t2, l2, err) && l2 == label && t2 == text, "builtin alias");
        CHECK(!Profile::LoadFightStateList("builtin:v999", t2, l2, err) && err.find("v102") != std::string::npos,
              "unknown builtin refused: %s", err.c_str());
        CHECK(!Profile::LoadFightStateList("", t2, l2, err), "empty refused");
        CHECK(!Profile::LoadFightStateList(work + "/no_such_list.json", t2, l2, err), "missing file refused");
        // only derived facts: names, kinds, offsets, sizes. No long hex runs (hashes) and only printable ASCII.
        int run = 0, longest = 0;
        bool ascii = true;
        for (char c : text) {
            ascii = ascii && ((c >= 0x20 && c < 0x7F) || c == '\n');
            const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
            run = hex ? run + 1 : 0;
            longest = longest > run ? longest : run;
        }
        CHECK(ascii, "builtin list is plain text");
        CHECK(longest < 16, "no hash-like hex run in the builtin list (longest %d)", longest);
        CHECK(text.find("\"regions\"") != std::string::npos && text.find("all_cpu_writable") != std::string::npos &&
                  text.find("main_stack") != std::string::npos,
              "builtin regions present");
        // the same regions as the research list (when that file is on this PC)
        std::ifstream in("D:\\jstars-ps4\\research\\synctest_regions_v102.json", std::ios::binary);
        if (in) {
            std::string research((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            std::string r2;
            for (char c : research)
                if (c != '\r')
                    r2 += c;
            const auto regions = [](const std::string& s) {
                const size_t a = s.find("\"regions\"");
                const size_t b = s.find(']', a);
                return a == std::string::npos || b == std::string::npos ? std::string() : s.substr(a, b - a);
            };
            CHECK(!regions(r2).empty() && regions(r2) == regions(text), "builtin regions == research list regions");
        }
        // a file: label from the text, CR ignored
        const std::string p1 = work + "/list_lf.json", p2 = work + "/list_crlf.json";
        std::ofstream(p1, std::ios::binary) << "{\n \"regions\": []\n}\n";
        std::ofstream(p2, std::ios::binary) << "{\r\n \"regions\": []\r\n}\r\n";
        std::string a, la, b, lb;
        CHECK(Profile::LoadFightStateList(p1, a, la, err) && Profile::LoadFightStateList(p2, b, lb, err) && la == lb &&
                  la.rfind("file-", 0) == 0 && la != label,
              "file labels %s %s", la.c_str(), lb.c_str());
        // N3c: the text itself comes back CR-free, so the manifest's region list hash (Fnv64 of the text, game_link)
        // matches between a CRLF copy and an LF copy too, not only the handshake label
        CHECK(a == b && a.find('\r') == std::string::npos && Profile::Fnv64(a) == Profile::Fnv64(b),
              "CRLF and LF list files give the same text and digest");
        // mixed endings normalise the same way
        const std::string p3 = work + "/list_mixed.json";
        std::ofstream(p3, std::ios::binary) << "{\r\n \"regions\": []\n}\r\n";
        std::string c, lc;
        CHECK(Profile::LoadFightStateList(p3, c, lc, err) && c == a && lc == la, "mixed endings");
        // builtin:v102 is unaffected: its text is exactly the list compiled into the exe
        std::string bt, bl;
        CHECK(Profile::LoadFightStateList("builtin:v102", bt, bl, err) &&
                  bt == std::string(FightState::kBuiltinV102) && bl == label,
              "builtin text unchanged");
    }

    // ---- config text and the refusal
    {
        FakeEnv e;
        e.v["JSTARS_NETPLAY"] = "host";
        e.v["JSTARS_NETPLAY_PROFILE"] = "tester";
        for (const auto& [k, v] : Profile::Defaults(e.Fn()))
            e.v[k] = v;
        const std::string base = Profile::ConfigText(e.Fn(), "base", "tb1-1a2b3c4", "builtin-v102-00000000");
        std::printf("  config text (%zu bytes): %s\n", base.size(), base.c_str());
        CHECK(base.size() <= kMaxConfigText, "fits the Hello field (%zu)", base.size());
        CHECK(base.size() + 200 <= kMaxConfigText, "room to grow in the Hello (%zu of %zu)", base.size(), kMaxConfigText);
        for (const char* k : {"mode=base", "build=tb1-1a2b3c4", "window=8", "det_time=1", "load_sync=1",
                              "fightstate=builtin-v102-00000000", "epoch=1764800000"})
            CHECK(base.find(k) != std::string::npos, "has %s", k);
        CHECK(base.find("profile") == std::string::npos, "the profile name itself is not compared");
        const std::string enh = Profile::ConfigText(e.Fn(), "enhanced", "tb1-1a2b3c4", "builtin-v102-00000000");
        CHECK(Profile::Fnv64(base) != Profile::Fnv64(enh), "mode changes the digest");
        const std::string why = ConfigDifferenceText(base, enh);
        CHECK(why == "The other player is set to Enhanced mode and you are on Base. Both players need the same mode: change "
                     "Mode in the launcher.",
              "mode text: %s", why.c_str());
        CHECK(base.find(" auto=") == std::string::npos, "no autostart field unless set (old digests unchanged)");
        {
            FakeEnv ae = e;
            ae.v["JSTARS_NETPLAY_AUTOSTART"] = "charsel";
            const std::string as_text = Profile::ConfigText(ae.Fn(), "base", "tb1-1a2b3c4", "builtin-v102-00000000");
            std::printf("  config text with autostart (%zu bytes)\n", as_text.size());
            // one word, last: everything before it is the base text unchanged (a cut tail loses only this word;
            // the digest covers the whole text, so the link is still refused)
            CHECK(as_text == base + " auto=charsel", "autostart word appended: %s", as_text.c_str());
            CHECK(Profile::Fnv64(as_text) != Profile::Fnv64(base), "autostart changes the digest");
            CHECK(ConfigDifferenceText(base, as_text) == "a different build. Both players need the same build.",
                  "autostart on one side only: a different build: %s", ConfigDifferenceText(base, as_text).c_str());
            CHECK(ConfigDifferenceDetail(base, as_text).find("menu autostart") != std::string::npos,
                  "the log names it: %s", ConfigDifferenceDetail(base, as_text).c_str());
            ae.v["JSTARS_NETPLAY_AUTOSTART_PROBE"] = "0";
            const std::string tl = Profile::ConfigText(ae.Fn(), "base", "tb1-1a2b3c4", "builtin-v102-00000000");
            CHECK(tl == base + " auto=charsel.timeline", "timeline route: %s", tl.c_str());
            ae.v["JSTARS_NETPLAY_AUTOSTART_MOVIE"] = "1";
            const std::string mv = Profile::ConfigText(ae.Fn(), "base", "tb1-1a2b3c4", "builtin-v102-00000000");
            CHECK(mv == base + " auto=charsel.timeline.movie", "movie kept: %s", mv.c_str());
            ae.v.erase("JSTARS_NETPLAY_AUTOSTART_MOVIE");
            ae.v.erase("JSTARS_NETPLAY_AUTOSTART_PROBE");
            ae.v["JSTARS_MENU_PROBE"] = "menu=X:u32:==:1";
            const std::string mp = Profile::ConfigText(ae.Fn(), "base", "tb1-1a2b3c4", "builtin-v102-00000000");
            CHECK(mp.find(" auto=charsel.probe-") != std::string::npos &&
                      Profile::Fnv64(mp) != Profile::Fnv64(as_text),
                  "custom probe digested: %s", mp.c_str());
        }
        {
            // the session save (online/session_save.h SaveId): a word only when the launcher set it. The link itself
            // proves both PCs start from the same save: different ids refuse (naming the setting, in plain words),
            // the same id links, none / none links.
            CHECK(base.find(" save=") == std::string::npos, "no save field unless set");
            FakeEnv se = e;
            const auto text_for = [&](const char* id) {
                se.v["JSTARS_NETPLAY_SAVE_ID"] = id;
                return Profile::ConfigText(se.Fn(), "base", "tb1-1a2b3c4", "builtin-v102-00000000");
            };
            const std::string host_save = text_for("host-0123456789abcdef");
            CHECK(host_save == base + " save=host-0123456789abcdef", "save word: %s", host_save.c_str());
            const std::string none_save = text_for("none");
            const auto info = [](const std::string& text, Role r) {
                HandshakeInfo i;
                i.role = r;
                i.build_label = "tb1-1a2b3c4";
                i.game_version = 102;
                i.config_text = text;
                i.config_digest = Profile::Fnv64(text);
                return i;
            };
            // mismatched digests refuse, on both PCs, with the same words
            const Verdict v1 = Compare(info(host_save, Role::Host), info(none_save, Role::Join));
            const Verdict v2 = Compare(info(none_save, Role::Join), info(host_save, Role::Host));
            CHECK(v1.reason == Refusal::Config && v2.reason == Refusal::Config, "different saves refuse");
            const std::string want = "Match settings differ between the two PCs: the session save differs. The "
                                     "two games started from different saves. Start the match again from the lobby.";
            CHECK(v1.message == want && v2.message == want, "plain words, both PCs: %s", v1.message.c_str());
            // matching digests link; none / none links
            CHECK(Compare(info(host_save, Role::Host), info(text_for("host-0123456789abcdef"), Role::Join)).Ok(),
                  "same host save links");
            CHECK(Compare(info(none_save, Role::Host), info(text_for("none"), Role::Join)).Ok(), "none / none links");
            CHECK(Compare(info(text_for("host-1111111111111111"), Role::Host), info(host_save, Role::Join)).reason ==
                      Refusal::Config,
                  "two different host saves refuse");
            se.v["JSTARS_NETPLAY_AUTOSTART"] = "charsel";
            const std::string with_auto = text_for("none");
            CHECK(with_auto == none_save + " auto=charsel", "the autostart word stays last: %s", with_auto.c_str());
        }
        FakeEnv w = e;
        w.v["JSTARS_NETPLAY_WINDOW"] = "4";
        const std::string w4 = Profile::ConfigText(w.Fn(), "base", "tb1-1a2b3c4", "builtin-v102-00000000");
        CHECK(ConfigDifferenceText(base, w4) == "a different build. Both players need the same build.",
              "window: player words: %s", ConfigDifferenceText(base, w4).c_str());
        CHECK(ConfigDifferenceText(base, w4).find("window") == std::string::npos &&
                  ConfigDifferenceText(base, w4).find("prediction") == std::string::npos,
              "no internal key in the player text");
        CHECK(ConfigDifferenceDetail(base, w4) == "prediction window (window) differs (theirs 4, yours 8)",
              "window log text: %s", ConfigDifferenceDetail(base, w4).c_str());
        FakeEnv d = e;
        d.v["JSTARS_NETPLAY_LOAD_SYNC"] = "2";
        CHECK(ConfigDifferenceDetail(base, Profile::ConfigText(d.Fn(), "base", "tb1-1a2b3c4", "builtin-v102-00000000"))
                      .find("load sync") != std::string::npos,
              "load sync named in the log");
        CHECK(ConfigDifferenceText(base, Profile::ConfigText(d.Fn(), "base", "tb1-1a2b3c4", "builtin-v102-00000000"))
                      .find("load sync") == std::string::npos,
              "load sync not named to the player");
        CHECK(ConfigDifferenceText(base, Profile::ConfigText(e.Fn(), "base", "tb1-1a2b3c4", "file-12345678")) ==
                  "a different build. Both players need the same build.",
              "list: a different build");
        CHECK(ConfigDifferenceText(base, Profile::ConfigText(e.Fn(), "base", "tb1-9999999", "builtin-v102-00000000"))
                      == "the build differs (theirs tb1-9999999, yours tb1-1a2b3c4). Both players need the same build.",
              "build named");
        for (const auto& [k, v, label] : {std::tuple{"JSTARS_NETPLAY_DET_AUDIO", "1", "frame-paced audio"},
                                          std::tuple{"JSTARS_NETPLAY_DET_CRI", "1", "CRI frame clock"},
                                          std::tuple{"JSTARS_NETPLAY_DET_AUDIO_FREE_MS", "0", "audio free-run limit"}}) {
            FakeEnv a = e;
            a.v[k] = v;
            const std::string why_a =
                ConfigDifferenceDetail(base, Profile::ConfigText(a.Fn(), "base", "tb1-1a2b3c4", "builtin-v102-00000000"));
            CHECK(why_a.find(label) != std::string::npos, "%s refuses the link: %s", k, why_a.c_str());
            CHECK(ConfigDifferenceText(base, Profile::ConfigText(a.Fn(), "base", "tb1-1a2b3c4", "builtin-v102-00000000"))
                      .find(label) == std::string::npos,
                  "%s: the player text names no switch", k);
        }
        CHECK(base.find("audio=0") != std::string::npos && base.find("cri=0") != std::string::npos &&
                  base.find("free_ms=2000") != std::string::npos,
              "audio words: %s", base.c_str());
        CHECK(ConfigDifferenceText(base, base).empty() && ConfigDifferenceText("", base).empty(), "nothing to name");
        // unset DET_TIME reads as 0, unset LOAD_SYNC as 1 (their real defaults)
        FakeEnv bare;
        bare.v["JSTARS_NETPLAY"] = "host";
        const std::string bt = Profile::ConfigText(bare.Fn(), "base", "dev-x", "none");
        CHECK(bt.find("det_time=0") != std::string::npos && bt.find("load_sync=1") != std::string::npos &&
                  bt.find("window=0") != std::string::npos && bt.find("state_sync=1") != std::string::npos,
              "effective defaults: %s", bt.c_str());

        // through the handshake
        HandshakeInfo a;
        a.role = Role::Host;
        a.core_protocol = 3;
        a.build_id = 1;
        a.game_version = 102;
        a.session_nonce = 77;
        a.config_text = base;
        a.config_digest = Profile::Fnv64(base);
        HandshakeInfo b = a;
        b.role = Role::Join;
        b.config_text = enh;
        b.config_digest = Profile::Fnv64(enh);
        const Verdict v = Compare(a, b);
        CHECK(v.reason == Refusal::Config &&
                  v.message.find("set to Enhanced mode and you are on Base. Both players need the same mode") !=
                      std::string::npos,
              "refusal names the mode: %s", v.message.c_str());
        CHECK(Compare(b, a).reason == Refusal::Config, "symmetric");
        uint8_t buf[1500];
        const size_t n = EncodeHello(a, true, buf, sizeof buf);
        HandshakeInfo back;
        bool hy = false;
        CHECK(n > 0 && n <= 512 && DecodeHello({buf, n}, back, hy) && back.config_text == a.config_text,
              "config text round trip (%zu bytes)", n);
        HandshakeInfo plain = a;
        plain.config_text.clear();
        const size_t n0 = EncodeHello(plain, false, buf, sizeof buf);
        CHECK(n0 > 0 && n0 < n && DecodeHello({buf, n0}, back, hy) && back.config_text.empty(),
              "Hello without the field still decodes");
        HandshakeInfo big = a;
        big.config_text = std::string(400, 'k');   // past the first field: the extension carries the rest
        size_t nb = EncodeHello(big, false, buf, sizeof buf);
        CHECK(nb > 0 && DecodeHello({buf, nb}, back, hy) && back.config_text == big.config_text, "400 bytes whole");
        big.config_text = std::string(2000, 'k');
        nb = EncodeHello(big, false, buf, sizeof buf);
        CHECK(nb > 0 && nb <= 1200 && DecodeHello({buf, nb}, back, hy) && back.config_text.size() == kMaxConfigText,
              "long text cut at kMaxConfigText");
        a.config_text = "mode=base x=\x01";
        const size_t nc = EncodeHello(a, false, buf, sizeof buf);
        CHECK(nc > 0 && DecodeHello({buf, nc}, back, hy) && back.config_text == "mode=base x=?", "text sanitized");
        CHECK(!DecodeHello({buf, nc - 1}, back, hy), "cut config text refused");
    }

    // ---- build label
    {
        CHECK(Profile::BuildLabel("{\"flavor\": \"tb1\", \"build_id\": \"tb1-1a2b3c4\"}", "abcdef0123") == "tb1-1a2b3c4",
              "from BUILD.json");
        CHECK(Profile::BuildLabel("", "abcdef0123") == "dev-abcdef0", "dev fallback");
        CHECK(Profile::BuildLabel("{\"build_id\": \"\"}", "abc") == "dev-abc", "empty id");
        CHECK(Profile::BuildLabel("{\"build_id\": \"has space\"}", "abc") == "dev-abc", "bad id");
        // N3b: BUILD.json is read next to the exe, whatever the working directory is
        namespace fs = std::filesystem;
        const fs::path exe_dir = fs::absolute(fs::path(work) / "exe dir");
        fs::create_directories(exe_dir);
        std::ofstream(exe_dir / "BUILD.json", std::ios::binary) << "{\"build_id\": \"tb1-5e5e5e5\"}";
        const fs::path elsewhere = fs::absolute(fs::path(work) / "start in");
        fs::create_directories(elsewhere);
        std::ofstream(elsewhere / "BUILD.json", std::ios::binary) << "{\"build_id\": \"tb1-wrong00\"}";
        const fs::path old_cwd = fs::current_path();
        fs::current_path(elsewhere); // a shortcut with another "Start in"
        const auto u8 = exe_dir.u8string();
        const std::string dir(u8.begin(), u8.end());
        CHECK(Profile::BuildLabelInDir(dir, "abcdef0123") == "tb1-5e5e5e5", "label from the exe's folder");
        CHECK(Profile::BuildLabelInDir(dir + "/", "abcdef0123") == "tb1-5e5e5e5", "trailing separator");
        fs::current_path(old_cwd);
        CHECK(Profile::BuildLabelInDir(fs::absolute(fs::path(work) / "no build here").string(), "abcdef0123") ==
                  "dev-abcdef0",
              "no BUILD.json: dev fallback");
        CHECK(Profile::BuildLabelInDir("", "abcdef0123") == "dev-abcdef0", "no exe folder: dev fallback");
    }
    return Check::Finish("netplay_profile_test");
}
