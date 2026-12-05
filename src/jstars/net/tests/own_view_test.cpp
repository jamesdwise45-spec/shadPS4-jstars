// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// own_view_test.cpp -- own screen in online fights (own_view.h): role -> half, the present layout (crop, scale to the
// window height, centred, pillarbox, never stretched) at common window sizes and the stock full-frame path, where the
// fork's overlays land (ping readout and FPS counter in the black bars), the decision over a whole session through
// the no-pause fight gate (menus / character select / stage select / loader full, the fight own half, the post-fight
// menu full again), and the setting (offline / netplay without the profile / tester profile / lobby / explicit 0;
// not in TesterEnv, not in the handshake config text).

#include <cmath>
#include <cstdio>
#include <map>
#include <string>

#include "jstars/net/netplay_profile.h"
#include "jstars/net/no_pause.h"
#include "jstars/net/own_view.h"
#include "jstars/net/tests/pair.h"
#include "jstars/netcore/tests/check.h"
#include "jstars/online/ping_meter.h"

using namespace JStars::Net;
namespace OV = JStars::Net::OwnView;

namespace {

bool Near(float a, float b) {
    return std::fabs(a - b) < 0.01f;
}

void TestSide() {
    CHECK(OV::SideFor(true) == OV::Side::Left, "host = player 1 = left half");
    CHECK(OV::SideFor(false) == OV::Side::Right, "joiner = player 2 = right half");
    // the same mapping as the session's local player (host_loop.h LocalPlayer(): host 0, joiner 1)
    CHECK(static_cast<int>(OV::SideFor(true)) == 0 && static_cast<int>(OV::SideFor(false)) == 1,
          "side index == local player index");
    CHECK(OV::Choose(true, true, true, true) == OV::Side::Left, "host in a linked fight: left");
    CHECK(OV::Choose(true, true, true, false) == OV::Side::Right, "joiner in a linked fight: right");
    CHECK(OV::Choose(false, true, true, true) == OV::Side::Full, "setting off: whole frame");
    CHECK(OV::Choose(true, false, true, false) == OV::Side::Full, "not linked (offline / ended): whole frame");
    CHECK(OV::Choose(true, true, false, true) == OV::Side::Full, "no fight (menus): whole frame");
    CHECK(OV::SideForSlot(0) == OV::Side::Left && OV::SideForSlot(1) == OV::Side::Right, "slot 0 left, slot 1 right");
    CHECK(OV::SideForSlot(-1) == OV::Side::Full && OV::SideForSlot(2) == OV::Side::Full, "unknown slot: whole frame");
    CHECK(OV::ChooseSlot(true, true, true, 1) == OV::Side::Right && OV::ChooseSlot(true, true, false, 1) ==
          OV::Side::Full, "ChooseSlot");
}

void TestLayout() {
    // 1280 x 720 game frame in a 1920 x 1080 window: the half (640 x 720) fills the height -> 960 x 1080, centred
    // the half without the divider: 634 x 720 source px (left x 0..634, right x 646..1280 of 1280)
    OV::Layout l = OV::Compute(OV::Side::Left, 1280, 720, 1920, 1080);
    CHECK(l.u0 == 0.0f && Near(l.u1 * 1280, 634) && l.v0 == 0.0f && l.v1 == 1.0f, "left: x 0..634, full height");
    CHECK(Near(l.dst.x, 484.5f) && Near(l.dst.y, 0) && Near(l.dst.w, 951) && Near(l.dst.h, 1080),
          "1080p: 951 x 1080 at x 484.5 (got %.1f,%.1f %.1fx%.1f)", l.dst.x, l.dst.y, l.dst.w, l.dst.h);
    CHECK(Near(l.dst.w / l.dst.h, 634.0f / 720.0f), "aspect kept (no stretch)");
    CHECK(Near(l.dst.h / 720.0f, l.dst.w / 634.0f), "same scale both ways (1.5)");
    const OV::Rect lb = OV::LeftBar(l, 1080), rb = OV::RightBar(l, 1920, 1080);
    CHECK(Near(lb.x, 0) && Near(lb.w, 484.5f) && Near(rb.x, 1435.5f) && Near(rb.w, 484.5f), "pillarbox each side");
    OV::Layout r = OV::Compute(OV::Side::Right, 1280, 720, 1920, 1080);
    CHECK(Near(r.u0 * 1280, 646) && r.u1 == 1.0f, "right: x 646..1280");
    CHECK(Near(r.dst.x, l.dst.x) && Near(r.dst.w, l.dst.w), "both halves placed the same");
    CHECK(l.u1 < 637.0f / 1280 && r.u0 > 645.0f / 1280, "the divider (637..640, glow to 645) is left out");
    // 1280 x 720 window: scale 1, 634 x 720 centred
    l = OV::Compute(OV::Side::Left, 1280, 720, 1280, 720);
    CHECK(Near(l.dst.x, 323) && Near(l.dst.w, 634) && Near(l.dst.h, 720), "720p window: 634 x 720 at 323");
    // 2560 x 1440: scale 2
    l = OV::Compute(OV::Side::Right, 1280, 720, 2560, 1440);
    CHECK(Near(l.dst.x, 646) && Near(l.dst.w, 1268) && Near(l.dst.h, 1440), "1440p: 1268 x 1440 at 646");
    // an HD game buffer (1920 x 1080 frame) gives the same picture shape
    l = OV::Compute(OV::Side::Left, 1920, 1080, 1920, 1080);
    CHECK(Near(l.dst.x, 484.5f) && Near(l.dst.w, 951), "1920 x 1080 frame: same layout");
    // a tall narrow window: fills the width instead, centred vertically (letterbox), still not stretched
    l = OV::Compute(OV::Side::Left, 1280, 720, 400, 900);
    CHECK(Near(l.dst.w, 400) && Near(l.dst.h, 400 * 720.0f / 634) && Near(l.dst.x, 0) &&
              Near(l.dst.y, (900 - 400 * 720.0f / 634) / 2),
          "narrow window: fills the width, centred vertically");
    CHECK(Near(OV::LeftBar(l, 900).w, 0) && Near(OV::RightBar(l, 400, 900).w, 0), "narrow window: no pillarbox");
    // whole frame: the stock fit (1280 x 720 -> 1920 x 1080, uv 0..1)
    l = OV::Compute(OV::Side::Full, 1280, 720, 1920, 1080);
    CHECK(l.u0 == 0 && l.u1 == 1 && Near(l.dst.x, 0) && Near(l.dst.w, 1920) && Near(l.dst.h, 1080), "full: stock");
    // degenerate sizes (minimised window, no frame): nothing drawn, no division by zero
    l = OV::Compute(OV::Side::Left, 1280, 720, 0, 0);
    CHECK(l.dst.w == 0 && l.dst.h == 0, "minimised: empty");
    l = OV::Compute(OV::Side::Left, 0, 0, 1920, 1080);
    CHECK(l.dst.w == 0 && l.dst.h == 0, "no frame: empty");
    CHECK(OV::Fit(1, 1, 100, 50).w == 50, "fit: square in 100 x 50 = 50");
}

// The fork's overlays are drawn by ImGui layers after the game image, in window coordinates (design 1920 x 1080
// letterboxed: ping_meter.h ToScreen, hub_art.cpp ToScreen). With the own screen they sit in the black bars.
void TestOverlays() {
    namespace P = JStars::Online::Ping;
    for (const auto [w, h] : {std::pair{1920.0f, 1080.0f}, std::pair{1280.0f, 720.0f}, std::pair{2560.0f, 1440.0f},
                              std::pair{3840.0f, 2160.0f}}) {
        for (const auto side : {OV::Side::Left, OV::Side::Right}) {
            const OV::Layout l = OV::Compute(side, 1280, 720, w, h);
            // the ping strip at its widest text: top left, wholly in the left bar
            const P::Box pb = P::ToScreen(P::StripBox(P::kMaxTextW), w, h);
            const OV::Rect ping{pb.x, pb.y, pb.w, pb.h};
            CHECK(OV::Inside(ping, OV::LeftBar(l, h)) && OV::ClearOfPicture(ping, l),
                  "%gx%g side %d: ping readout in the left bar", w, h, int(side));
            // the emulator's FPS counter (top right, ping_meter.h kKeepOut): in the right bar
            const P::Box fb = P::ToScreen(P::kKeepOut[5], w, h);
            const OV::Rect fps{fb.x, fb.y, fb.w, fb.h};
            CHECK(OV::Inside(fps, OV::RightBar(l, w, h)) && OV::ClearOfPicture(fps, l),
                  "%gx%g side %d: FPS counter in the right bar", w, h, int(side));
            // the tester status strip (top right, 570 design px wide) is wider than the bar: it overlaps the
            // picture's top-right corner (the half's top HUD box, y < 127 of 720) by at most 106 design px
            const P::Box sb = P::ToScreen(P::kKeepOut[4], w, h);
            const float overlap = (l.dst.x1() - sb.x) / (w / 1920.0f);
            CHECK(overlap <= 106.0f && sb.y1() <= h * 127.0f / 720.0f, "%gx%g: status strip overlap %.1f design px",
                  w, h, overlap);
        }
    }
}

// The decision over one session, fed from the no-pause fight gate as game_link.cpp does (UpdatePauseGate).
constexpr uint64_t kCharsel = (uint64_t{5} << 32) | 0x7be340, kStage = (uint64_t{8} << 32) | 0x7c62d0,
                   kLoader = (uint64_t{10} << 32) | 0x7cad40, kBattle = 0;
void TestSession() {
    for (const bool host : {true, false}) {
        NoPause::Gate g;
        uint32_t el = 0;
        const auto run = [&](int n, uint64_t scene, uint64_t owner, bool counting) {
            for (int i = 0; i < n; ++i) {
                if (owner != 0 && counting)
                    ++el;
                g.Update(NoPause::Sample{owner, owner != 0, owner != 0 ? el : 0, scene});
            }
            return OV::Choose(true, true, g.InFight(), host);
        };
        const OV::Side own = host ? OV::Side::Left : OV::Side::Right;
        CHECK(run(100, kBattle, 0, false) == OV::Side::Full, "boot (key 0 before any scene): whole frame");
        CHECK(run(200, kCharsel, 0, false) == OV::Side::Full, "character select: whole frame");
        CHECK(run(50, kStage, 0, false) == OV::Side::Full, "stage select: whole frame");
        CHECK(run(100, kLoader, 0, false) == OV::Side::Full, "loading: whole frame");
        CHECK(run(1, kBattle, 0x2'0f4f'd340, false) == own, "first battle frame: own half");
        CHECK(run(600, kBattle, 0x2'0f4f'd340, true) == own, "fight: own half");
        CHECK(run(int(NoPause::kEndStill) + 5, kBattle, 0x2'0f4f'd340, false) == OV::Side::Full,
              "KO + post-fight menu (timer still): whole frame");
        el = 0;
        CHECK(run(5, kBattle, 0x2'0f4f'd340, true) == own, "restart: own half again");
        CHECK(run(300, kCharsel, 0, false) == OV::Side::Full, "re-select: whole frame");
        CHECK(run(60, kBattle, 0, false) == own, "fight 2 (owner not found): own half");
        CHECK(run(10, (uint64_t{3} << 32) | 0x7c1490, 0, false) == OV::Side::Full, "main menu: whole frame");
    }
}

// Own pad -> own fighter -> shown half, over two host loops (pair.h; the toy game stands in for the guest): each PC's
// pad carries its marker (host 0x8000, joiner 0x4000). The half each PC shows is chosen from its session local player
// (HostLoop::LocalPlayer, what game_link.cpp uses); the game pad slot of that half (0 left, 1 right) must run with this
// PC's own pad on BOTH PCs, and never with the other PC's.
void TestPairOwnership() {
    Pair::SimRun r = Pair::DefaultSim(0x0A3E'0000ULL);
    r.adaptive = false;
    r.delay = 2;
    r.frames = 600;
    r.link.delay_ms = 20;
    r.link.jitter_ms = 4;
    const auto res = Pair::RunSim(r);
    CHECK(res.finished, "pair: finished (%lld / %lld)", (long long)res.s0->reached, (long long)res.s1->reached);
    const Pair::Side* pcs[2] = {res.s0.get(), res.s1.get()};
    for (int i = 0; i < 2; ++i) {
        const Pair::Side& me = *pcs[i];
        const int slot = me.loop->LocalPlayer();
        const OV::Side side = OV::ChooseSlot(true, true, true, slot);
        CHECK(side == (i == 0 ? OV::Side::Left : OV::Side::Right), "PC %d shows the %s half", i + 1,
              i == 0 ? "left" : "right");
        size_t bad = 0, n = 0;
        for (const Pair::Side* view : pcs) { // the frames as each PC's game ran them
            for (size_t f = 8; f < view->ran.size(); ++f, ++n) {
                const uint16_t bt = view->ran[f][size_t(static_cast<int>(side))].buttons;
                if (!(bt & Pair::kMarker[i]) || (bt & Pair::kMarker[1 - i]))
                    ++bad;
            }
        }
        CHECK(n > 1000 && bad == 0, "PC %d: the shown half's fighter runs with this PC's pad (%zu of %zu frames off)",
              i + 1, bad, n);
    }
    std::string why;
    CHECK(Pair::ExactDelayOwnership(*res.s0, *res.s1, 2, why) && Pair::ExactDelayOwnership(*res.s1, *res.s0, 2, why),
          "pair: each pad ran at its own slot: %s", why.c_str());
}

void TestSetting() {
    CHECK(!OV::SettingOn(nullptr) && !OV::SettingOn("") && !OV::SettingOn("0"), "off: unset, empty, 0");
    CHECK(OV::SettingOn("1"), "on: 1");
    CHECK(std::string(OV::kEnvVar) == "JSTARS_NETPLAY_OWN_VIEW", "variable name");
    CHECK(Profile::Tester().own_view, "tester profile: on");

    std::map<std::string, std::string> env;
    const auto get = [&env](const char* n) -> const char* {
        const auto it = env.find(n);
        return it == env.end() ? nullptr : it->second.c_str();
    };
    const auto find = [](const Profile::EnvList& l, const char* k) -> std::string {
        for (const auto& [a, b] : l)
            if (a == k)
                return b;
        return "<unset>";
    };
    CHECK(find(Profile::Defaults(get), OV::kEnvVar) == "<unset>", "offline: not set (no change offline)");
    env["JSTARS_NETPLAY"] = "host";
    CHECK(find(Profile::Defaults(get), OV::kEnvVar) == "<unset>", "netplay without the profile: not set");
    env["JSTARS_NETPLAY_PROFILE"] = "tester";
    CHECK(find(Profile::Defaults(get), OV::kEnvVar) == "1", "tester profile host: on by default");
    env["JSTARS_NETPLAY"] = "join:ABCD-EFGH";
    CHECK(find(Profile::Defaults(get), OV::kEnvVar) == "1", "tester profile join: on by default");
    env["JSTARS_NETPLAY"] = "join:lobby";
    CHECK(find(Profile::Defaults(get), OV::kEnvVar) == "1", "lobby join: on by default");
    env[OV::kEnvVar] = "0";
    CHECK(find(Profile::Defaults(get), OV::kEnvVar) == "<unset>", "an explicit 0 wins over the profile");
    env[OV::kEnvVar] = "1";
    CHECK(find(Profile::Defaults(get), OV::kEnvVar) == "<unset>", "an explicit 1 is kept as is");
    // the launcher copies TesterEnv() over its own environment (lobby starts too): the setting is not in it, so a 0
    // in the launcher's environment reaches the game
    CHECK(find(Profile::TesterEnv(), OV::kEnvVar) == "<unset>", "not in the launcher's TesterEnv()");

    // display only: never in the handshake config text, so the digest is the same on and off
    env.erase(OV::kEnvVar);
    for (const auto& [k, v] : Profile::Defaults(get))
        env[k] = v;
    CHECK(env[OV::kEnvVar] == "1", "defaults applied");
    const std::string on = Profile::ConfigText(get, "base", "tb1-1a2b3c4", "builtin-v102-00000000");
    env[OV::kEnvVar] = "0";
    const std::string off = Profile::ConfigText(get, "base", "tb1-1a2b3c4", "builtin-v102-00000000");
    CHECK(on == off && Profile::Fnv64(on) == Profile::Fnv64(off), "config text and digest unchanged by the setting");
    CHECK(on.find("own_view") == std::string::npos && on.find("OWN_VIEW") == std::string::npos,
          "no own_view word in the config text");
}

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    TestSide();
    TestLayout();
    TestOverlays();
    TestSession();
    TestPairOwnership();
    TestSetting();
    return Check::Finish("own_view_test");
}
