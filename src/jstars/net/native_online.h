// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// native_online.h -- online matches where each PC draws only its own player's view (solo layout / HUD). Netcore
// support, pure and host-tested (tests/native_online_test.cpp); the game side is glue/native_glue.cpp, every address
// native_addresses.h.
//
// Direction (2026-12-04): the fight stays Free Battle 2P with both local pads injected on both PCs (today's sink);
// the solo screen (net/glue/solo_screen.h, JSTARS_NETPLAY_NATIVE_SCREEN=1) draws one view of this PC's player. This file's
// ACTIVE part for that (on with the screen setting, or with JSTARS_NETPLAY_NATIVE_ONLINE=1):
//   * the settings (kEnvScreen / kEnvMe; one source of the defaults: the launch profile, netplay_profile.h
//     Settings::native_screen; the screen word is in the handshake config text, ME is not);
//   * the per-PC ranges (SoloRanges; native_local.h): the two-views flag, the view list copy, the view words + me
//     (G+0x3f8, the battle cameras and ctrl+0x37c are equal on both PCs and stay compared). Kept out of every
//     cross-PC hash and compare, restored as this PC's own on a resim load;
//   * the ownership check (CheckSolo): this PC's pad -> its session player (= ME) -> the pad read it is injected as
//     -> that team's human fighter, on the pad -> the fighter drawn. Anything not proven is a FAILURE.
//
// PARKED (kept, compiled, not pursued; only under kEnvTakeover as well): moving fights into the game's own Online
// Battle mode -- the per-slot record sink (SlotBufferSink), the share pad arm words and the pad-take patch
// (native_patch.h), the online-mode ownership (CheckOwnership) and the sender-side camera invert.
//
// Setting: JSTARS_NETPLAY_NATIVE_ONLINE ("1" on; default off). Off: nothing here runs. On: "native=<table version>"
// joins the handshake config text (both PCs must agree); per-PC values never do.
//
// Parked design notes (online mode): the game takes every fighter's input from a per-slot record buffer in guest
// memory; the sink writes each session player's input into the record of that player's net slot before the frame
// runs (re-runs included). The local slot is the NET SLOT of battle player `me`, not the host / joiner role.
// Ported in part from the owner's earlier project (jsp_net_native_fight: the record layout with previous / newly
// pressed words, the per-slot take, the swapped-control check), rewritten for the PS4 eboot.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "jstars/netcore/types.h"

namespace JStars::Net::NativeOnline {

inline constexpr const char* kEnvVar = "JSTARS_NETPLAY_NATIVE_ONLINE";
/// The solo screen (net/glue/solo_screen.h: each PC draws only its own player) and its player choice. The screen setting
/// turns on the per-PC ranges and the ownership check here too; it is in the handshake config text, ME is not (it
/// differs between the PCs by design). Defaults: netplay_profile.cpp (tester profile: screen on, ME from the role).
inline constexpr const char* kEnvScreen = "JSTARS_NETPLAY_NATIVE_SCREEN";
inline constexpr const char* kEnvMe = "JSTARS_NETPLAY_NATIVE_ME";
/// Testing only, until the address lane confirms the patch table: "1" also applies unconfirmed patches.
/// PARKED online-mode takeover: "1" (together with the setting) runs it in an Online Battle scene. Off by default.
inline constexpr const char* kEnvTakeover = "JSTARS_NETPLAY_NATIVE_TAKEOVER";
inline constexpr const char* kEnvUnconfirmed = "JSTARS_NETPLAY_NATIVE_UNCONFIRMED";

/// On only for exactly "1".
bool SettingOn(const char* v);
/// JSTARS_NETPLAY_NATIVE_ONLINE, read once.
bool Enabled();
// The solo screen setting and this PC's player: netplay_profile.h SoloScreen() / SoloScreenPlayer() (one source).
/// The handshake config text word ("native" = "<table version>") when on; empty when off.
std::string ConfigWord(const char* setting_value);

// ---- the record the game reads per slot ----------------------------------------------------------------------------

/// The game's button bits for one Input8 (0x34f5e0 translation, research/PAD_FIELDS_USED.md): face / shoulder / d-pad
/// / L3 / R3 / OPTIONS, L2 / R2 from the digital bits, and the stick direction bits of the deadzoned sticks.
uint32_t GameButtons(const Netcore::Input8& in);
/// One stick after the game's radial deadzone (0.25, 0x34f6d8): axes in [-1, 1].
void StickAxes(uint8_t bx, uint8_t by, float* x, float* y);
/// A deadzoned axis quantised like 0x34350: trunc((f + 1) / (2 / 255)).
uint8_t QuantiseAxis(float f);

struct RecordLayout {
    uint32_t stride = 20;
    int buttons = 0x00; // u32 game buttons
    int sticks = 0x04;  // lx ly rx ry bytes
    int flags = -1;     // u32; -1 = not written (value unknown)
    uint32_t flags_value = 0;
    int prev = 0x0C;    // u32 previous buttons (-1 = none)
    int pressed = 0x10; // u32 newly pressed = cur & ~old prev (-1 = none)
};
/// The layout native_addresses.h describes.
RecordLayout DefaultLayout();

/// One fighter's command conversion (0x85300 / 0x85ac0): action bit i is set when mask[i] != 0 and the game bits hold
/// every bit of it; 0x100000 is also set while a left-stick direction (0xF000) is held. Sticks: q(lx), q(-ly),
/// q(rx), q(-ry): the camera invert is the sender's (SenderInput), so both PCs write identical records.
inline constexpr int kActions = 29;
struct CommandTable {
    bool known = false; // false: no record is written for this slot (refused, counted)
    std::array<uint32_t, kActions> mask{};
};
/// This PC's input as sent: rx / ry negated (byte 255 - b) per this PC's own camera options (camera bit 0 rx, bit 1
/// ry), as the game's online sender does. The value sent, recorded and replayed is the post-invert one.
Netcore::Input8 SenderInput(Netcore::Input8 in, uint32_t camera_options);
/// The defaults the game writes (native_addresses.h kDefaultCommandMasks), known.
CommandTable DefaultCommandTable();
uint32_t Command(const CommandTable& t, uint32_t game_bits);

/// Fills `rec` (layout.stride bytes) for input `in`: command, sticks, flags, previous = `prev_command` (the command of
/// the same player's input of the previous frame, from netcore's history, never from guest memory: a rewind cannot
/// leave a stale edge base) and newly pressed = cur & ~prev, as the game's own pad take makes them. False (rec
/// untouched) without a known table.
bool EncodeRecord(const RecordLayout& layout, const CommandTable& table, const Netcore::Input8& in,
                  uint32_t prev_command, uint8_t* rec);

// ---- slots ---------------------------------------------------------------------------------------------------------

inline constexpr int kPlayers = 6;   // battle player table entries
inline constexpr int kSlots = 4;     // records

struct PlayerTable {
    std::array<int32_t, kPlayers> net{-1, -1, -1, -1, -1, -1}; // net slot, < 0 = COM / none
    std::array<uint16_t, kPlayers> member{};                     // room member id
};

struct SlotMap {
    bool ok = false;
    std::array<int8_t, Netcore::kMaxPlayers> slot_of_player{-1, -1, -1, -1};
    int my_net = -1;
    std::string why; // when !ok
};
/// 2 players: session player `local_player` (this PC) -> net slot of battle player `me`; the other session player ->
/// the one other human's net slot. Refused (ok = false) for anything else (no `me`, a COM `me`, not exactly one other
/// human, a net slot outside the records, duplicate net slots).
SlotMap MapSlots(const PlayerTable& t, int me, int local_player, int num_players);

// ---- input sinks ---------------------------------------------------------------------------------------------------

class InputSink {
public:
    virtual ~InputSink() = default;
    virtual const char* Name() const = 0;
    /// Every run frame (first runs and re-runs), before the guest runs it.
    virtual void OnFrame(Netcore::Frame frame, const Netcore::InputFrame& in) = 0;
    /// What a pad read of `read_player` (0 = pad 1) returns this frame; false: leave the read as it is.
    virtual bool PadRead(int read_player, const Netcore::InputFrame& in, Netcore::Input8* out) const = 0;
};

/// Today's sink (Free Battle 2P): pad read k returns session player k's input, k = 0, 1.
class TwoPadSink final : public InputSink {
public:
    const char* Name() const override {
        return "two local pads";
    }
    void OnFrame(Netcore::Frame, const Netcore::InputFrame&) override {}
    bool PadRead(int read_player, const Netcore::InputFrame& in, Netcore::Input8* out) const override;
};

struct GuestMem {
    std::function<bool(uint64_t addr, void* dst, size_t n)> read;
    std::function<bool(uint64_t addr, const void* src, size_t n)> write;
};

struct SlotBufferConfig {
    uint64_t base = 0; // record 0 (resolved); 0 = not known: only the pad 1 read is served
    // Re-checked before every record write: the qword at mode_obj must still be mode_vptr (the online mode object the
    // base came from; a freed or replaced object is never written). 0 = no check.
    uint64_t mode_obj = 0, mode_vptr = 0;
    uint32_t count = 4;
    RecordLayout layout;
    std::array<CommandTable, kSlots> tables{}; // per slot: the fighter on it
};

/// The native sink: records at base + slot * stride; pad 1 returns this PC's own input, other pads read neutral
/// (disconnected).
class SlotBufferSink final : public InputSink {
public:
    SlotBufferSink(SlotBufferConfig cfg, GuestMem mem, int local_player, int num_players, const SlotMap& map);
    const char* Name() const override {
        return "per-slot buffer";
    }
    void OnFrame(Netcore::Frame frame, const Netcore::InputFrame& in) override;
    bool PadRead(int read_player, const Netcore::InputFrame& in, Netcore::Input8* out) const override;

    struct Stats {
        uint64_t frames = 0, writes = 0, failed = 0, no_table = 0, stale_mode = 0, first_runs = 0;
        std::array<uint64_t, kSlots> local_to_slot{}; // frames whose non-neutral local input went to each slot
        uint64_t local_active = 0;                    // frames with a non-neutral local input
    };
    const Stats& GetStats() const {
        return stats_;
    }
    int LocalSlot() const {
        return local_player_ >= 0 && local_player_ < Netcore::kMaxPlayers ? map_.slot_of_player[size_t(local_player_)]
                                                                           : -1;
    }

private:
    SlotBufferConfig cfg_;
    GuestMem mem_;
    int local_player_ = 0;
    int num_players_ = 2;
    SlotMap map_;
    Stats stats_;
    // the inputs each recent frame last ran with (re-runs overwrite): the edge base of the next frame
    static constexpr size_t kRing = 64;
    std::array<Netcore::Frame, kRing> ring_frame_{};
    std::array<Netcore::InputFrame, kRing> ring_in_{};
    Netcore::Frame newest_ = Netcore::kNoFrame;
};

/// A non-neutral input (any button, or a stick outside the game's deadzone).
bool Active(const Netcore::Input8& in);

// ---- fighter controllers ------------------------------------------------------------------------------------------

struct Controller {
    uint64_t ctrl = 0;    // component + 0x200
    int32_t player = -1;  // battle player index (ctrl+0x10)
    int32_t source = 0;   // 1 pad, 2 online records, 3 CPU, 4 replay (ctrl+0x14)
    int32_t port = -1;    // the pad port it reads (ctrl+0x08); -1 = not read
    uint32_t camera = 0;  // ctrl+0x37c
};
/// The fighter controllers (native_addresses.h): reads through `mem.read`, eboot base `eboot`.
std::vector<Controller> FindControllers(const GuestMem& mem, uint64_t eboot);
/// Native online needs every human fighter (net slot >= 0) on source type 2 (online records): a human still on its
/// pad (type 1) would read this PC's own pad on both PCs (desync). False with *why.
bool SourcesOk(const PlayerTable& t, const std::vector<Controller>& c, std::string* why);
/// The camera options of `me`'s controller (0 when not found).
uint32_t MyCamera(const std::vector<Controller>& c, int me);

// ---- ownership -----------------------------------------------------------------------------------------------------

struct OwnFacts {
    int local_player = -1; // this PC's session player (pad 1 sends it)
    int me = -1;           // guest `me`
    int view = -1;         // the fighter whose view is drawn; -1 = address unknown (verdict Unknown, never "ok")
    int me_source = -1;    // source type of me's controller (ctrl+0x14; 2 = reads the online records), -1 = not found
    int me_net_now = -1;   // me's net slot re-read from the player table at check time (what its controller reads)
    int my_member = -1;    // this PC's room member id (Route B': host 1, joiner 2), -1 = unknown: me's member must be it
    PlayerTable table;
    SlotMap map;
    std::array<uint64_t, kSlots> local_to_slot{}; // SlotBufferSink::Stats
    uint64_t local_active = 0;
};
enum class Own : uint8_t { Ok, Swapped, Unknown };
struct OwnVerdict {
    Own own = Own::Unknown;
    int slot = -1;    // this PC's slot
    int fighter = -1; // the battle player on that slot
    std::string line; // the log line's text
};
OwnVerdict CheckOwnership(const OwnFacts& f);
const char* ToString(Own o);

// ---- online battle scene -------------------------------------------------------------------------------------------

/// The online battle scene: battle kind == Online (G+4 == 2) and the scene manager's key reads 0 (battle scene,
/// no_pause.h) after a non-zero key was seen once (boot reads 0 too).
class SceneGate {
public:
    /// One first-run boundary. True while in the online battle scene.
    bool Update(uint32_t battle_kind, uint64_t scene_key);
    /// The same for any fight scene: `fight` = fighter controllers present (Free Battle single view).
    bool UpdateFight(bool fight, uint64_t scene_key);
    bool In() const {
        return in_;
    }

private:
    bool seen_scene_ = false;
    bool in_ = false;
};

// ---- single view (Free Battle 2P, ACTIVE) ---------------------------------------------------------------------------

/// One per-PC range, save-local (native_local.h Range without the dependency).
struct SoloRange {
    std::string name;
    uint64_t addr = 0;
    uint64_t size = 0;
};
/// The per-PC ranges for single view, all save-local (0 = not resolved: left out): the two-views flag (G+0x18), the
/// view list copy G+0x48144..+0x4814b, the view words + me (G+0x48150..+0x4815b). Sorted. NOT here on purpose: the
/// two-views copy G+0x3f8, the battle cameras and ctrl+0x37c (equal on both PCs: stay compared; native_addresses.h).
std::vector<SoloRange> SoloRanges(uint64_t two_views, uint64_t view_word_a, uint64_t view_words);

/// JSTARS_NETPLAY_NATIVE_ME: "0" / "1" -> 0 / 1, anything else (unset, empty, old "alt") -> `dflt`.
int MeSetting(const char* v, int dflt);

struct SoloFacts {
    int local_player = -1;   // this PC's session player (its pad 1 sends it)
    int reader = -1;         // the pad read this PC's input is injected as (two-pad sink: = local_player), -1 unknown
    int me_setting = -1;     // the solo screen's player (Profile::SoloScreenPlayer); -1 = unknown
    int fighter = -1;        // the first human (role != 3, control 1) of team `reader` (G+0x34 / G+0x4c); -1 = none
    int fighter_source = -2; // ctrl+0x14 of that fighter's controller; -2 = no such controller
    int fighter_port = -2;   // ctrl+0x08 of that fighter's controller; -1 = not read, -2 = no such controller
    int port_fighter = -2;   // the player of the pad controller (source 1) on port `reader`; -1 = none, -2 = not read
    int two_views = -1;      // G+0x18; -1 = not read
    int view0 = -1;          // view word 0 (G+0x48150): the fighter drawn while one view is drawn; -1 = not read
    int me = -1;             // G+0x48158 (logged only)
};
/// Ok only when every link is proven: the input goes to pad read L (= this PC's session player; the two-pad sink
/// defines it), the solo screen's player setting is L too, team L's human fighter exists, its controller is on the
/// pad (source 1) and reads pad port R, the pad controller on port R is that same fighter, one view is drawn
/// (G+0x18 == 0) and it shows that fighter. The port facts are what proves "this PC's pad drives the fighter drawn"
/// (the team pick alone assumes team == port). A proven mismatch is Swapped; anything missing is Unknown (a failure,
/// never "ok"). line = "ownership: pad 1 -> session player L (ME M) -> pad read R -> team R fighter P (source S, port
/// T) -> port R drives Q -> drawn V (two views F, me X): ok | SWAPPED (why) | FAILED unknown (why)".
OwnVerdict CheckSolo(const SoloFacts& f);

} // namespace JStars::Net::NativeOnline
