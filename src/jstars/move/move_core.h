// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// move_core.h -- movement overhaul v1, the pure part (host tests, no emulator): the tuning table, the per-fighter
// state kept in guest memory, and the per-tick rules. move_v1.cpp reads the game, calls Pre / Post around the action
// arbiter's per-frame pick (eboot 0x512a0) and applies what they return.
//
// Rules (research/MOVEMENT_OVERHAUL_PLAN.md section H, owner v3): Enhanced only, player-controlled fighters only.
// Everything here is a pure function of the fighter's game state, the synced pad input the game already holds for
// this tick and the FighterState below (which lives in guest memory, so the snapshot, resim and the fight hash cover
// it). No host clock, no host randomness.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace JStars::Move {

// ---- tuning --------------------------------------------------------------------------------------------------------

// Every number of the prototype. Speeds in game units per second (the game's own unit: run 6, stock dash loop 14),
// angles in degrees, times in game ticks (30 per second). Defaults are the built-in values; a JSON file overrides any
// subset (keys = the member names).
struct Tuning {
    // feature switches
    bool fast_fall = true;
    bool block_jump = true;
    bool dash = true;
    bool dash_cancel = true;
    bool free_movement = true;
    bool guard_slide = true;

    // shared
    float request_prio = 100.0f; // priority of our native action requests (the game's own are 1..3)
    float stick_deadzone = 0.3f; // left stick magnitude below this = neutral
    int buffer_ticks = 4;        // input buffer of every new input
    int hitstun_lo = 47;         // damage / reaction action ids (seen: 47, 49, 55, 56, 58, 60, 62, 64; 83 is the
    int hitstun_hi = 82;         // charge, so the range stops below it): nothing new starts from these

    // 1. fast fall (right stick down flick in the air)
    float ff_hi = 0.7f;            // right stick down past this ...
    float ff_lo = 0.3f;            // ... coming from below this ...
    int ff_flick_ticks = 2;        // ... within this many ticks
    float ff_gravity_scale = 4.2f; // gravity scale (gravity +0x30) while fast falling; the stock jump uses 1.4
    float ff_t_kick = 0.0f;        // if > 0: gravity time (+0x28) raised to at least this on activation (s)

    // 2. block jump (R1 held, Cross, Cross)
    int bj_window = 8; // second Cross within this many ticks of the first

    // 3. ground dash
    float dash_burst_speed = 16.0f;    // speed of the burst (first dash_burst_ticks ticks)
    float dash_run_speed = 14.0f;      // speed while R2 stays held after the burst (stock dash loop: 14)
    int dash_burst_ticks = 6;          // length of the burst
    int dash_rhythm_ticks = 4;         // last ticks of the burst where a re-dash keeps top speed
    float dash_turn_slow = 30.0f;      // turn rate (deg/tick) at speed 0
    float dash_turn_fast = 6.0f;       // turn rate (deg/tick) at burst speed
    float dash_skid_angle = 100.0f;    // stick this far from the dash direction = skid turn
    float dash_skid_decel = 2.0f;      // speed lost per tick while skidding
    float dash_reverse_angle = 135.0f; // stick flip + R2 inside the burst = instant reversal
    float dash_early_factor = 0.6f;    // re-dash before the rhythm window: speed times this
    float dash_redash_accel = 1.5f;    // speed gained per tick toward the target after a slow re-dash
    float dash_settle_decel = 1.0f;    // speed lost per tick from burst to run speed
    float dash_stop_friction = 6.0f;   // skid after release: the game's impulse decay (per second, P+0xad0)

    // 4. combo cancels (H6, owner revision 12-05): out of an attack of cancel_actions, from the window start through
    // the end of the action, only R1 (block cancel: straight into guard, a moving fighter slides) and Cross (jump
    // cancel) cancel directly. Movement comes out of the block-cancel guard: R2 = dash, R1 + flick = step.
    std::vector<int> cancel_actions; // empty = the built-in list (23..46, 88..133; hitstun and 83 never)
    int cancel_delay_hit = 1;        // window opens this many ticks after the attack connected (hit hook)
    int cancel_delay_block = 1;      // same after a guarded hit (needs a block event: not separated yet, see notes)
    bool cancel_on_whiff = true;     // owner 12-05: whiffs cancel too ...
    int cancel_delay_whiff = 4;      // ... this many ticks after the attack started (active frames not read yet)
    bool direct_dash_cancel = false; // the earlier rule (R2 straight out of an attack), kept for comparison
    int bc_move_delay_ticks = 0;     // the block-cancel guard takes R2 / step this many ticks after it started
    float step_flick = 0.7f;         // left stick flick (from below stick_deadzone to this within 2 ticks) = step
    int followup_attack = 23;        // Square out of a dash / slide requests this action (-1 = off; 23 = rush 1)

    // 5. movement is free: no stamina spent by these action ids
    std::vector<int> free_actions; // empty = the built-in list (8, 9, 10, 11, 16, 22)

    // 6. guard-slide (R1 during a dash or run keeps the speed)
    float slide_friction = 3.0f; // impulse decay while sliding (per second, P+0xad0)
    float slide_min_speed = 1.0f; // slower than this: no slide (stock dead stop)

    // 7. air movement (H7): ground speed carried into the jump, stick drift with acceleration, landing keeps it
    bool air_carry = true;
    float air_friction = 0.6f;   // per second, on the carried horizontal speed
    float air_accel = 1.2f;      // u/s gained per tick toward the stick (full tilt)
    float air_max_speed = 8.2f;  // drift alone accelerates up to this (stock run jump carry 8.2); faster carry decays
    bool land_carry = true;      // landing keeps the horizontal speed (skid, or guard-slide with R1 held)

    // 8. wavedash (H8): R1 + stick in the jump squat or low / early in the air = down into a guard-slide
    bool wavedash = true;
    int wd_window = 6;           // airborne ticks after takeoff that still count
    float wd_height = 1.5f;      // or: lower than this above the takeoff height
    float wd_speed = 18.0f;      // slide speed at full stick tilt (scaled by tilt)
    float wd_friction = 4.0f;    // slide friction (per second)
    bool wd_step = true;         // owner 12-05: the wavedash plays the character's step (16) as the visual; our
                                 // slide moves it and ends it (below slide_min_speed -> stand, or guard with R1)
    float wd_fall_t = 8.0f;      // gravity time forced on an airborne wavedash (lands in about 1 tick)

    // 11. leader switch (H11): L2 + a right-stick flick. Detection only for now (event + probe log); the switch
    // itself needs the support fighter to be battle-capable (MOVEMENT_V1_RESULTS 9)
    bool leader_switch = true;
    int ls_window = 3;           // L2 press and the flick within this many ticks of each other
    float ls_flick_hi = 0.7f;    // right stick magnitude past this ...
    float ls_flick_lo = 0.3f;    // ... coming from below this within 2 ticks
    int ls_buffer_ticks = 3;     // inputs pressed in this many ticks up to the switch stay with the outgoing fighter
                                 // (1..3: the state keeps the last 3 ticks)
    int ls_cooldown_ticks = 0;
    float ls_slide_speed = 20.0f;    // entry slide of the incoming fighter (not used until the switch exists)
    float ls_slide_friction = 4.0f;
    int ls_slide_target = 0;         // 0 toward the opponent, 1 to the outgoing fighter's spot

    // probes (log only, no game writes)
    float dash_start_drive = 14.0f; // loop drive the dash adds after the pick when H9 skips the start phase (14 u/s)
    bool dash_rm_comp = true;       // dash start phase: subtract the dash-in animation's own motion (run e: it ramps
                                    // 0.48 -> 1.39 u/tick over the last 5 start ticks on top of our speed)
    bool dash_in_anim_skip = false; // H9 test: on the dash start tick (phase 1) move the playing animation to its last
                                    // tick, for a phase branch on "animation finished" (op 1) / frame (op 16) [R]
    bool dash_in_skip = false;      // H9 (off: run e, the timer write did not end the start phase; the first-tick drive does the work): push the dash's script phase timer past the dash-in on the start tick
    float dash_in_seconds = 0.54f;  // dash-in length (16 ticks) [R: run c 0.54 cut phase 1 to 9 ticks, run d 2.0 did nothing]; the timer is *(P+0x150) +0x10 (state +0x18, s +0x1c)
    bool ls_hud_swap = true;        // H11: swap the player objects' fighter (HUD face / name / bars follow the switch)
    bool ls_suppress_l2 = true;     // H11: clear L2 on the switch tick (the stock support call)
    int ls_experiment = 0;          // H11 probe runs only: 1 = swap the controller sources of leader and partner
    bool probe_queue = false;       // log the arbiter queue (kind, id, flags, prio, phase) on each tick it is not empty
    int request_kind = 0;           // kind (desc+0) of our native requests; the game's own use 0 (run c queue probe;
                                    // kind = id gave jumps without the squat / rise). -1 = the action id (run b / c)
    int jump_request_kind = 1;      // kind of our jump requests (run d: kind 0 out of guard / charge / dash / attack is
                                    // ended by the game after 1 tick; run e: kind 1 gives the full jump, air 28-31 ticks)
    int step_request_kind = -1;     // kind of our step requests; -1 = 16 (as run b / c, where steps worked)
    bool probe_phase_timer = false; // H9: on a dash start, list objects that look like the script phase timer

    // 10. direction changes (H10)
    int face_smooth_ticks = 3;   // the facing turns to a new dash direction over this many ticks (1 = snap);
                                 // the velocity changes on the input tick

    bool InHitstun(int action) const {
        return action >= hitstun_lo && action <= hitstun_hi;
    }
    bool CancelAllowed(int action) const;
    bool Free(int action) const;
    // FNV-1a 64 over every value (goes into the guest block, so the fight hash sees two different tables).
    std::uint64_t Digest() const;
};

/// Overrides `t` with the keys of a JSON object. Unknown keys and bad values are listed in `note` (not fatal). False
/// only when the text is not a JSON object.
bool ParseTuning(std::string_view json_text, Tuning* t, std::string* note);
/// The table as JSON (every key, the current values).
std::string TuningJson(const Tuning& t);

// ---- game constants (CUSA01593 v1.02, research/MOVEMENT_BASELINE.md) ------------------------------------------------

inline constexpr int kActStand = 0, kActGuard = 1, kActTurn = 4, kActJump = 8, kActRun = 10, kActDash = 11,
                     kActStep = 16, kActFreeFall = 22, kActCharge = 83;

// ---- per-fighter state (guest memory, fixed layout) -----------------------------------------------------------------

inline constexpr std::uint32_t kStateMagic = 0x3256534du; // "MSV2" (192-byte layout)

struct FighterState {
    std::uint32_t magic;
    std::uint32_t done_tick;    // tick + 1 of the last Pre (0 = never)
    std::uint32_t flags;        // kFlag*
    std::int32_t prev_action;   // action after the last Post
    std::uint32_t action_tick;  // tick the current action started
    std::uint32_t hit_tick;     // tick + 1 of the last connect of an own attack (0 = none)
    std::int32_t hit_action;    // action id during that connect
    std::uint32_t cross_tick;   // tick + 1 of the last Cross press with R1 held (0 = none)
    std::uint32_t jump_until;   // block jump buffered until this tick + 1 (0 = none)
    std::uint32_t dash_until;   // R2 (dash) buffered until this tick + 1
    std::uint32_t cancel_until; // R2 (dash cancel) buffered until this tick + 1
    std::uint32_t ff_tick;      // tick + 1 of the last right stick down flick
    float ry1, ry2;             // right stick y one and two ticks ago (down = +1)
    float dash_yaw;             // dash direction (rad, 0 = +z, dir = (sin, cos))
    float dash_spd;             // dash speed (u/s)
    std::int32_t dash_age;      // ticks since the burst (re)started
    float vel_x, vel_z;         // horizontal velocity of the last tick (u/s)
    std::int32_t stamina_pre;   // stamina before the arbiter ran this tick
    std::uint32_t events;       // count of rule events (debug, also hashed)
    std::int32_t last_event;    // kEv* of the last event
    std::uint32_t last_event_tick;
    float slide_x, slide_z;     // carried slide / skid velocity for the next tick (u/s), kept by us (kFlagSlide)
    float slide_fric;           // its friction (per second)
    std::uint32_t guard_until;  // R1 (guard-slide) buffered until this tick + 1
    float keep_yaw;             // facing kept through a guard-slide start (kFlagKeepYaw)
    std::uint32_t xjump_until;  // Cross buffered (cancel / dash / skid jump)
    std::uint32_t step_until;   // left stick flick buffered (step out of R1)
    float lmag1, lmag2;         // left stick magnitude one and two ticks ago
    std::uint32_t sq_until;     // Square buffered (follow-up attack out of a dash / slide)
    float face_yaw;             // shown facing while our dash runs (smoothed toward dash_yaw)
    std::int32_t air_ticks;     // airborne ticks of the current jump
    float takeoff_y;            // height at the jump start
    float preset_x, preset_z;   // slide velocity for the next guard start (kFlagPreset)
    float preset_fric;
    float pos_y_pre;            // height seen in this tick's Pre
    std::uint32_t l2_tick;      // tick + 1 of the last L2 press
    std::uint32_t rflick_tick;  // tick + 1 of the last right-stick flick that may switch
    float rmag1, rmag2;         // right stick magnitude one and two ticks ago
    std::uint32_t ls_tick;      // tick + 1 of the last leader-switch event
    std::uint32_t ls_mask;      // command bits pressed on the switch tick and the 2 ticks before (outgoing fighter)
    std::uint32_t pressed1, pressed2; // command bits pressed one and two ticks ago
};
static_assert(sizeof(FighterState) == 192);

inline constexpr std::uint32_t kFlagFastFall = 1u << 0;
inline constexpr std::uint32_t kFlagDash = 1u << 1;    // our dash model runs this action
inline constexpr std::uint32_t kFlagSlide = 1u << 2;   // guard-slide (or dash skid) carried into the action
inline constexpr std::uint32_t kFlagStopping = 1u << 3; // we requested the end of the dash
inline constexpr std::uint32_t kFlagPreset = 1u << 5;      // the next guard start slides with preset_x/z
inline constexpr std::uint32_t kFlagAir = 1u << 6;         // we own the horizontal air velocity (slide_x/z)
inline constexpr std::uint32_t kFlagBlockJumped = 1u << 7; // this jump came from a block jump
inline constexpr std::uint32_t kFlagWavedash = 1u << 8;    // airborne wavedash: down now, guard-slide on landing
inline constexpr std::uint32_t kFlagL2Hold = 1u << 10;
inline constexpr std::uint32_t kFlagWdStep = 1u << 11; // wavedash: the game's step (16) plays, the slide is ours
inline constexpr std::uint32_t kFlagWdPos = 1u << 12;  // ... and the step ignored the impulse: we move the position     // H11: L2 of a switch still held: hidden from the game
inline constexpr std::uint32_t kFlagBlockCancel = 1u << 9; // this guard came from a block cancel (R1 out of an attack)
inline constexpr std::uint32_t kFlagKeepYaw = 1u << 4;  // guard-slide start: facing pointed at the target for the
                                                        // pick (no auto-turn), put back to keep_yaw after it

enum Event : std::int32_t {
    kEvNone = 0,
    kEvFastFall = 1,
    kEvBlockJump = 2,
    kEvDashStart = 3,
    kEvDashReverse = 4,  // flip + R2 in the burst
    kEvDashRhythm = 5,   // re-dash in the rhythm window
    kEvDashEarly = 6,    // re-dash before the window
    kEvDashLate = 7,     // re-dash after the burst
    kEvDashStop = 8,
    kEvDashCancel = 9,
    kEvSlide = 10,
    kEvStaminaKept = 11,
    kEvDashRequest = 12,
    kEvGuardRequest = 13, // R1 in a run / dash / skid: guard requested natively, facing kept
    kEvCancelGuard = 14,  // R1 out of an attack (block cancel)
    kEvCancelStep = 15,
    kEvCancelJump = 16,
    kEvFollowup = 17,     // Square out of a dash / slide
    kEvAirCarry = 18,     // jump started with the ground speed
    kEvLand = 19,         // landing kept the air speed
    kEvWavedash = 20,
    kEvSlideStep = 21,
    kEvMoveJump = 22,     // Cross out of a dash / skid
    kEvLeaderSwitch = 23, // L2 + right-stick flick (H11; detection only)
};

inline constexpr std::uint32_t kBlockMagic = 0x564f4d4au; // "JMOV"
inline constexpr int kMaxFighters = 9;

struct Block {
    std::uint32_t magic;
    std::uint32_t version;
    std::uint64_t tuning_digest;
    std::uint32_t ticks; // Pre calls that ran (all fighters)
    std::uint32_t reserved[11];
    FighterState f[kMaxFighters];
};
static_assert(sizeof(Block) == 64 + 192 * kMaxFighters); // 1792 B: fits the 2048 B tail (eboot+0x82f800)

// ---- per-tick rules -----------------------------------------------------------------------------------------------

struct Buttons {
    bool held = false, pressed = false;
};

// What the game shows for one player fighter this tick (read before the arbiter's pick).
struct PreIn {
    std::uint32_t tick = 0;
    int action = 0;
    int phase_kind = 0;
    bool grounded = true;
    Buttons cross, r1, r2, square, l2;
    std::uint32_t pressed_bits = 0; // all command bits pressed this tick (the switch buffer)
    float lx = 0, ly = 0; // left stick (game floats, -1..1)
    float ry = 0;         // right stick y, down = +1 (camera invert undone)
    float rx = 0;         // right stick x
    float yaw = 0;        // facing (rad)
    float pos_y = 0;      // height (u)
    bool stick_yaw_ok = false;
    float stick_yaw = 0;  // world yaw of the left stick (the game's own camera math), valid if stick_yaw_ok
    bool target_ok = false;
    float target_yaw = 0; // yaw toward the lock-on target, valid if target_ok
    float vel_x = 0, vel_z = 0; // horizontal velocity of the last tick (u/s)
    float a70_x = 0, a70_z = 0; // the game's drive velocity (u/s) as of the last tick
    int stamina = 0;
    bool queue_full = false;    // the arbiter's request queue has no room
};

struct PreOut {
    int request = -1;              // action id to request natively (-1 = none)
    bool set_yaw = false;
    float yaw = 0;
    bool set_gravity_scale = false;
    float gravity_scale = 0;
    bool kick_gravity_t = false;
    float gravity_t = 0;
    bool leader_switch = false; // H11 event this tick (s.ls_mask = the buffered command bits)
    bool suppress_l2 = false;   // H11: clear L2 in the controller this tick (switch tick, then until L2 is released)
};

// Read after the pick (the action may have changed inside it).
struct PostIn {
    std::uint32_t tick = 0;
    int action = 0;
    int phase_kind = 0;
    float yaw = 0;
    bool stick_yaw_ok = false;
    float stick_yaw = 0;
    bool target_ok = false;
    float target_yaw = 0;
    float a70_x = 0, a70_z = 0;
    float a80_x = 0, a80_z = 0;   // our impulse as it stands before the Post write (last tick's)
    int stamina = 0;
    bool dash_in_skipped = false; // H9 pushed the dash start phase's timer this tick: the loop drive arrives this tick
};

struct PostOut {
    bool set_yaw = false;
    float yaw = 0;
    bool set_impulse = false;      // P+0xa80 (x, z) and the decay P+0xad0 / hold P+0xad4
    float imp_x = 0, imp_z = 0;
    float decay = 0, hold = 0;
    bool set_turn_rate = false;    // P+0xc04
    float turn_rate = 0;
    bool zero_costs = false;       // status +0x118 / +0x11c (stamina cost of this action)
    bool set_stamina = false;
    int stamina = 0;
    bool set_gravity_scale = false;
    float gravity_scale = 0;
    bool add_pos = false;          // move the transform position by (pos_dx, pos_dz) this tick (wavedash step that
    float pos_dx = 0, pos_dz = 0;  // ignores the impulse)
};

/// Before the arbiter picks (once per tick per player fighter).
PreOut Pre(const Tuning& t, FighterState& s, const PreIn& in);
/// After the pick. `pre_action` = the action the fighter had in Pre.
PostOut Post(const Tuning& t, FighterState& s, const PostIn& in, int pre_action);
/// An attack of this fighter connected (the game copied a hit record to P+0xc10).
void OnConnect(FighterState& s, std::uint32_t tick, int action);

/// Smallest signed difference a - b of two angles (rad), in (-pi, pi].
float AngleDiff(float a, float b);

} // namespace JStars::Move
