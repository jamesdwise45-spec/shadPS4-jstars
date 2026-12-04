// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// latency_probe_core.h -- input-to-screen latency, measured from game state (no camera). Pure logic (standard
// library only) so host tests can drive it with synthetic frames; the emulator glue is jstars/latency_probe.cpp.
//
// A watch starts at a press: a scripted pad-script press (kind "script": its injection time is known), or a rising
// edge of a probe button in what the game's pad read returned without a scripted press behind it (kind "seen": the
// other PC's player under netplay, or a real pad / keyboard press). From then on every presented frame boundary's
// sample of the pressing player's fighter is compared with the sample taken at the press (the baseline):
//   state  status component +0x110 (state id) differs from the baseline
//   jump   height (transform +0x94) or vertical velocity (+0xb4) left the baseline
//   move   the fighter stood still at the press and now has moved or has horizontal velocity
//   anim   time-in-animation (status +0xfc) went backwards (a new animation started)
// The reaction frame is the first sample where a trigger signal (default state|jump|move; anim is recorded but does
// not trigger, because idle loops restart their animation on their own) fired. Re-run samples (resim rewinds) are
// skipped: the screen never shows them, so a press corrected by a rewind counts from the first presented frame after
// the correction. The reaction's image is the first flip submitted after the reaction boundary (the state read there
// is the result of the previous frame's simulation, which the render thread flips next); its present time ends the
// measurement. The flip submitted just before that boundary is the lower bound (present_lo_ms).
//
// Which fighter: Config::fighter_of_player, or auto (default): the first fighter that was idle at the press and
// reacts, until a player's presses agree on one fighter, which is then the only one watched (see Config).
//
// Game frames: offline a boundary is the first main-thread pad read after a flip, one per game frame. Under netplay
// every main-thread pad read is a boundary, and in 2P the game reads pad 1 then pad 2 each frame, so there are two
// boundaries per game frame. With Config::group_pad_reads, a boundary whose pad index (Sample::read_pad) is higher
// than the previous boundary's continues the same game frame and is not sampled: frame counts (press_frame,
// latency_frames, timeouts, quiet windows) are game frames. reads_per_frame reports the reads seen per game frame.
// The ms columns come from the clock and the presents only and do not depend on this.
//
// Robustness: a press counts only if the fighter was quiet (no signal over `quiet_frames` presented samples before
// the press) -- `quiet` column; the analyzer drops unquiet presses. Every on-field fighter is checked too, and the
// first one(s) to react are written (`first_fighters`), so a control swap (own pad moves the other fighter) shows.
#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

namespace JStars::LatencyProbe {

constexpr int kMaxFighters = 9; // the fight-state items tf0..tf8 / st0..st8
constexpr int kMaxPlayers = 4;

enum Signal : uint32_t {
    kState = 1u << 0,
    kJump = 1u << 1,
    kMove = 1u << 2,
    kAnim = 1u << 3,
};
/// "state|jump" for a signal mask, "-" for none.
std::string SignalNames(uint32_t mask);
/// Parses "state,jump,move,anim" (also '|' or '+' separated). Unknown words are ignored; returns 0 for none.
uint32_t ParseSignals(const std::string& text);

struct FighterSample {
    bool valid = false;
    int32_t state = 0;
    float anim_t = 0;
    float x = 0, y = 0, z = 0;
    float vx = 0, vy = 0, vz = 0;
};

struct NetInfo {
    bool netplay = false;
    int delay = -1;
    double rtt_ms = -1;
    uint64_t resims = 0;     // session rewinds so far
    int max_depth = 0;       // deepest rewind so far
    uint64_t mispredicted = 0;
};

/// One frame boundary (main thread): the fighters' state as the previous frame left it.
struct Sample {
    double t_ms = 0;  // probe clock
    bool rerun = false; // the frame that produced this state was a resim re-run (never presented)
    int read_pad = -1;  // controller index (0 = pad 1) of the pad read that made this boundary; -1 unknown
    std::array<FighterSample, kMaxFighters> fighters{};
    NetInfo net;
};

struct Config {
    int timeout_frames = 45;  // presented frames after the press without a reaction: row with reaction -1
    int extra_frames = 10;    // after the reaction, keep watching this long to fill the other signal columns
    int quiet_frames = 10;    // presented samples before the press that must be signal-free
    int present_wait = 90;    // presented samples to wait for the reaction flip's present before giving up
    int dedupe_frames = 20;   // a "seen" edge this soon after another watch of the same player is ignored
    float pos_eps = 0.02f;    // world units
    float vel_eps = 0.005f;   // world units per frame
    float anim_eps = 0.004f;  // seconds
    uint32_t triggers = kState | kJump | kMove;
    uint32_t probe_buttons = 0; // rising edges of these start "seen" watches (0: no seen watches)
    // Fighter index of each player; -1 = auto: the press is credited to the first fighter that was quiet at the press
    // and reacts ("first"), and once a player's presses agree (learn_votes reactions, a strict majority on one
    // fighter) that fighter is watched ("learned"). The roster order differs between modes (1P: P1 = 0; 2P: P2 has
    // been 3 or 4), so a fixed default would be wrong somewhere.
    //
    // Once two or more players have pressed (2P), the learned owner is chosen from who reacts FIRST instead: a
    // press whose first reaction (any fighter) comes within learn_window frames credits every fighter that fired
    // first. A player's owner is the fighter with the best score (own firsts minus the other players' firsts on that
    // fighter) if that score is at least learn_votes and beats every other fighter's, and the fighter was first on
    // at least a third of that player's credited presses (in a fight the owner is often hit or busy). A
    // COM partner, a support or an effect slot that reacts to everybody's presses scores near zero, and the owner
    // is busy so often in a fight that "quiet at the press" alone picks the wrong fighter. 1P keeps the quiet vote.
    std::array<int, kMaxPlayers> fighter_of_player{-1, -1, -1, -1};
    int learn_votes = 3;
    int learn_window = 4;
    // Group consecutive boundaries with rising pad index into one game frame (on under netplay's per-read boundary).
    bool group_pad_reads = false;
};

struct Row {
    std::string kind;          // "script" or "seen"
    int id = 0;                // watch number (1-based, in press order)
    int player = -1;           // game player (0 = P1)
    int fighter = -1;          // the fighter whose reaction counts (-1: none reacted in auto mode)
    std::string owner_source;  // "set" (configured), "learned" (earlier presses), "first" (first quiet fighter to react)
    uint32_t buttons = 0;
    int64_t press_frame = -1;  // presented-frame index of the press (the frame whose simulation reads it)
    double press_ms = -1;      // probe clock at the press
    double press_abs_ms = -1;  // steady clock since its epoch (QPC on Windows: comparable between two copies on one PC)
    int64_t seen_frame = -1;   // first frame the game's pad read returned the button (script: after the press)
    bool seen_in_rerun = false;
    int64_t reaction_frame = -1;
    uint32_t signals = 0;      // trigger signals that fired on the reaction frame
    int64_t state_frame = -1, jump_frame = -1, move_frame = -1, anim_frame = -1;
    std::string first_fighters; // fighters whose trigger fired first ("0", "0|1"), "-" if none
    std::string fired;          // every fighter that fired in the window, "fighter:frame|...", "-" if none
    bool owner_first = false;   // the watched fighter is among them
    bool quiet = false;
    double reaction_ms = -1;    // probe clock at the reaction boundary
    double present_ms = -1;     // present of the first flip submitted after the reaction boundary
    double present_lo_ms = -1;  // present of the flip submitted just before it
    double present_abs_ms = -1;
    int64_t latency_frames = -1;
    double latency_ms = -1;     // present_ms - press_ms
    double frame_ms = -1;       // mean presented game-frame interval from press to reaction
    int reads_per_frame = 1;    // boundaries (pad reads) per game frame at the press (1 offline, 2 in 2P netplay)
    int rerun_samples = 0;      // re-run boundaries between press and reaction (frames corrected by rewinds)
    NetInfo net;                // at the reaction frame (at timeout if none)
};

/// Signals of `cur` against the press baseline `base` and the previous presented sample `prev`.
uint32_t Signals(const FighterSample& base, const FighterSample& prev, const FighterSample& cur, const Config& cfg);

class Detector {
public:
    explicit Detector(const Config& cfg) : cfg_(cfg) {}

    /// A scripted press of `player` at probe time `t_ms` (call after the boundary's OnSample).
    void OnPress(int player, uint32_t buttons, double t_ms, double abs_ms);
    /// What one pad read of `player` returned to the game. `rerun`: the read belongs to a resim re-run frame.
    void OnGameInput(int player, uint32_t buttons, bool rerun, double t_ms, double abs_ms);
    /// A frame boundary (main thread).
    void OnSample(const Sample& s);
    /// Game frame number `seq` (1-based, counted since process start) was handed to video out. Presented frames only,
    /// never re-run flips (they complete without a present).
    void OnFlipSubmitted(uint64_t seq);
    /// Submitted frame `seq` reached the screen (video out presents in submit order).
    void OnPresent(uint64_t seq, double t_ms, double abs_ms);
    /// Writes out every pending watch as it stands (end of run).
    void Flush();

    /// Rows finished since the last call.
    std::vector<Row> TakeRows();
    /// True while a watch waits for samples (the glue reads netplay info only then).
    bool Watching() const;
    /// Presented-frame index of the next sample.
    int64_t Frame() const { return frame_; }
    /// True if a boundary of pad `read_pad` would continue the current game frame (group_pad_reads): OnSample ignores
    /// its fighters, so the glue need not read them.
    bool ContinuesFrame(int read_pad) const {
        return cfg_.group_pad_reads && read_pad >= 0 && last_read_pad_ >= 0 && read_pad > last_read_pad_;
    }
    /// Boundaries per game frame (the most common count over the recent game frames; 1 until known).
    int ReadsPerFrame() const;
    /// The fighter the auto owner currently picks for `player` (-1: not learned yet). Configured owners not included.
    int LearnedOwner(int player) const;

    static std::string CsvHeader();
    static std::string CsvLine(const Row& r);

private:
    struct Watch {
        Row row;
        FighterSample base[kMaxFighters];
        FighterSample prev[kMaxFighters];
        int64_t fighter_fired[kMaxFighters];
        int64_t sig_frame[kMaxFighters][4];
        uint32_t candidates = 0;    // fighters whose reaction may count
        int64_t done_at = -1;       // presented frame after which the watch stops sampling
        uint64_t reaction_flip = 0; // submit sequence of the reaction's flip (0: not yet)
        int64_t present_deadline = -1;
        bool sampling = true;
    };
    void StartWatch(Watch& w, int player);
    void Finish(Watch& w);
    bool TryPresent(Watch& w);
    bool QuietBefore(int fighter) const;
    int LearnedOwnerFirsts(int player) const;
    void EndGameFrame();

    Config cfg_;
    int64_t frame_ = 0;       // presented samples so far
    int next_id_ = 1;
    bool have_last_ = false;
    Sample last_;             // newest presented sample
    std::deque<Sample> history_; // presented samples, newest last (quiet check)
    std::vector<Watch> watches_;
    std::vector<Row> done_;
    uint64_t submits_ = 0;    // flips submitted so far
    uint64_t presents_ = 0;   // flips presented so far
    std::deque<std::pair<uint64_t, std::pair<double, double>>> present_times_; // seq -> (t, abs)
    std::array<uint32_t, kMaxPlayers> last_input_{};
    std::array<int64_t, kMaxPlayers> last_watch_frame_{-1000000, -1000000, -1000000, -1000000};
    std::array<std::array<int, kMaxFighters>, kMaxPlayers> votes_{}; // auto owner: quiet reactions per fighter
    std::array<std::array<int, kMaxFighters>, kMaxPlayers> firsts_{}; // auto owner 2P: first to react per fighter
    std::array<int, kMaxPlayers> credited_{};  // presses with a first reaction within learn_window
    // Game-frame grouping of boundaries.
    int last_read_pad_ = -1;
    int reads_in_frame_ = 0;
    std::deque<int> reads_hist_; // reads of the recent completed game frames
};

} // namespace JStars::LatencyProbe
