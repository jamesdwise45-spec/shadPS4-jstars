// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <vector>

#include "common/types.h"
#include "jstars/netcore/types.h"

namespace Libraries::Pad {
struct OrbisPadData;
}

namespace JStars::Resim {
class RequestSource;
}

// Connects the delay-based host loop to the game's pad reads (1v1: host = player 1, joiner =
// player 2). Developer switch until the hub's Host/Join screens drive it; off unless set:
//   JSTARS_NETPLAY=host            host on UDP port 31415 (next free port if busy)
//   JSTARS_NETPLAY=host:31500      host on that port
//   JSTARS_NETPLAY=join:<code>     join with a join code
//   JSTARS_NETPLAY=join:@<file>    join with the code read from a file
//   JSTARS_NETPLAY_ONLINE=1        listen on all interfaces (default: this PC only, for two copies
//                                  on one PC)
//   JSTARS_NETPLAY_HOST_IP=a.b.c.d the address the join code tells the joiner (default 127.0.0.1 offline;
//                                  online hosting refuses to start without it or JSTARS_NETPLAY_BIND_IP)
//   JSTARS_NETPLAY_BIND_IP=a.b.c.d online: listen on this adapter only (also the advertised address when
//                                  HOST_IP is unset)
//   JSTARS_NETPLAY_SESSION=<hex>   host: use this session nonce (the launcher can then make the join code
//                                  itself, before the game starts); default random
//   JSTARS_NETPLAY_END_EXIT_S=N    close the game N s after a match ended (tester profile: 8); 0 = stay
//   JSTARS_NETPLAY_PROFILE=tester  the shipped settings (jstars/net/netplay_profile.h); unset variables
//                                  get the profile's values at process start
//   JSTARS_NETPLAY_NO_PAUSE=1      no pause menu in online fights: OPTIONS cleared from this PC's input
//                                  in the battle scene (jstars/net/no_pause.h); the tester profile's default,
//                                  =0 keeps the pause menu (tests); both PCs must agree (config text)
//   JSTARS_NETPLAY_OWN_VIEW=1      own screen: during a linked fight each PC presents only its own half of the
//                                  split screen (host left, joiner right), pillarboxed (jstars/net/own_view.h);
//                                  the tester profile's default, =0 shows the whole frame; display only (not in
//                                  the config text, the PCs may differ)
//   Session files on every match end: JSTARS_SESSION_DIR or user/jstars/sessions/<stamp>-<side>
//                                  (jstars/net/match_files.h)
//   JSTARS_NETPLAY_CODE_FILE=path  where the host writes its join code (default
//                                  user/jstars/join_code.txt); the code is never logged
//   JSTARS_NETPLAY_WINDOW=N        resim mode (1..24 frames of prediction; both PCs must use the
//                                  same N). Default 0 = delay-based. Needs JSTARS_FIGHTSTATE (the
//                                  fight-state region list) and the pad read registered through the
//                                  boundary thunk (jstars/resim/resim_link.h); the boundary hook then
//                                  drives the match and this file only supplies the session.
//   Delay-based only (jstars/net/state_sync.h): start-state sync + sync check, on with JSTARS_NETPLAY:
//   JSTARS_NETPLAY_STATE_SYNC=0    off (A/B runs)
//   JSTARS_NETPLAY_SEED_LIST=file  item list "name chain size [seed|check]" (default: compiled-in v1.02 list:
//                                  global RNG = seed; timer + 9 fighters' tf/st = check); must match on both PCs
//   JSTARS_NETPLAY_SYNC_M0=1       also check the JSTARS_M0_HASH parts
//   JSTARS_NETPLAY_SYNC_EVERY=N    sync check every N frames (default 60, 0 = off)
//   JSTARS_NETPLAY_DET_TIME=1      frame-derived process time / TSC on the main thread + pad timestamps
//                                  (jstars/net/det_time.h); JSTARS_NETPLAY_DET_TIME_US = period (33333)
//   Latency (netplay only, on by default; each =0 turns one off for A/B runs):
//   JSTARS_NETPLAY_PACE=0          time sync does not slew the vblank period (jstars/net/pace.h)
//   JSTARS_NETPLAY_FAST_SLEW=1     up to 4.5 % slew while the PCs are >= 1 frame apart (default +1 % / -0.5 %)
//   JSTARS_NETPLAY_HOLD=<frames>   hold one boundary when this far ahead for 60 frames (default 3, 0 = off)
//   JSTARS_NETPLAY_EVENT_WAIT=0    wait for the other PC's input with 1 ms sleeps instead of the socket event
//   JSTARS_NETPLAY_RX_THREAD=0     no receive thread (packets read and timed at the frame boundary)
//   JSTARS_NETPLAY_RESEND_US=<us>  mid-frame resend of unacknowledged inputs (default 8000, 0 = off)
//   JSTARS_NETPLAY_SUGGEST=0       no provisional inputs (new presses sent between boundaries)
//   JSTARS_NETPLAY_KEEP_PRESSES=0  a delay lowering drops the overlapped inputs (default: presses carried)
//   JSTARS_NETPLAY_SAVE_GAP=<n>    resim saves: 1 = every predicted frame (default), 0 = netcore default 4
// Turns on the frame clock. Every gameplay frame waits for both players'
// inputs; this PC's pad 1 drives this player's fighter, the other PC's pad drives the other one.
namespace JStars::Net {
struct NetStats; // host_loop.h
}

//
// Session replay + event log (jstars/net/session_trace.h, replay_file.h):
//   JSTARS_REPLAY_RECORD=1         record replay.jrp + events.jsonl in <user>/jstars/sessions/<session id>-<side>
//                                  (the tester profile sets it; offline play records too when it is set by hand)
//   JSTARS_REPLAY=<replay.jrp>     the replay player: runs the game offline with the recorded switches and the
//                                  recorded inputs of both players, compares the recorded checksums and writes
//                                  JSTARS_REPLAY_RESULT (default <replay>.result.json); JSTARS_REPLAY_STOP=1 ends at
//                                  the first mismatch; JSTARS_REPLAY_EXIT_S=N closes the game N s after the end
namespace JStars::Net::GameLink {

bool Enabled();

/// Process start (main(), before the game mode and the netplay defaults are read): JSTARS_REPLAY=<file> reads the
/// replay and sets the recorded switches (JSTARS_NETPLAY=replay). False without JSTARS_REPLAY.
bool ApplyReplayEnv();

/// Offline recording (JSTARS_REPLAY_RECORD=1, no JSTARS_NETPLAY): every pad read when netplay is off.
bool OfflineRecordOn();
void OnOfflinePadRead(int player, bool boundary, Libraries::Pad::OrbisPadData* data, int count);

/// Called by scePadRead after the real read. `player` is the pad's player index (0 = pad 1),
/// -1 if unknown. `boundary` is true for the first read of a gameplay frame. Rewrites the samples
/// with the synchronized inputs while a match is linked.
void OnPadRead(int player, bool boundary, Libraries::Pad::OrbisPadData* data, int count);

/// "Delay-based - delay 2 - 34 ms - sync OK" while linked, empty otherwise.
std::string StatusLine();

/// Own screen (own_view.h, JSTARS_NETPLAY_OWN_VIEW): the half of the split screen the present pass shows, -1 = the
/// whole frame (offline, not linked, outside a running fight, setting off), 0 = left (player 1, host), 1 = right
/// (player 2, joiner). Display only. Any thread (the present thread, every frame): atomic loads only.
int OwnViewSide();

/// The local player leaves the linked session (lobby: Circle held on the "Connecting..." cover, the post-match
/// "Return to main menu", the autostart's cap): tells the other PC and ends here, as closing the window does, but the
/// game keeps running until the end path closes it. False when no link is running (nothing to tell). Any thread.
bool Leave();

/// The game is closing (window closed): a running match is ended with a notice to the other PC, and this side's
/// session files are written if the match end did not write them yet. No-op without JSTARS_NETPLAY.
void OnExit();

// ---- resim mode (JSTARS_NETPLAY_WINDOW > 0), used by the boundary hook in jstars/resim/resim_link.cpp ----

/// Prediction window (0 = delay-based).
int ResimWindow();
/// The boundary hook is installed (called by Resim::Link::RegisterPadRead). Without it resim mode
/// turns netplay off with an error instead of letting the game run unsynchronized.
void AttachResim();
/// The session as a request source (the socket opens and the handshake starts on first use).
Resim::RequestSource& ResimSource();
/// True once per boundary read on this thread (cleared by the call); `player` = that read's pad.
bool TakeBoundary(int* player);
/// This PC's pad 1 as of the latest read.
Netcore::Input8 LocalInput();
/// Inputs of the frame the game runs now: every later read of this frame returns them.
void SetFrameInputs(const Netcore::InputFrame& inputs);
/// Writes one player's input into a read's samples (what every netplay read returns).
void ApplyInput(const Netcore::Input8& in, Libraries::Pad::OrbisPadData* data, int count);

/// Resim mode: local prediction cap (0 = lockstep until the game can be saved and rewound).
void SetPredictionLimit(int frames);
/// Resim mode: measured cost of one re-run frame and the per-tick re-run budget (ms) for the adaptive delay
/// (values <= 0 keep the current one). Applied when the session starts if it does not exist yet.
void SetResimCost(double sim_ms, double budget_ms);
struct ResimNetInfo {
    Netcore::Frame confirmed = Netcore::kNoFrame, finalized = Netcore::kNoFrame, current = 0;
    Netcore::Frame agreed = Netcore::kNoFrame;
    u64 checkpoints_agreed = 0, predicted = 0, mispredicted = 0, resims = 0;
    u64 masked = 0; // predicted inputs that differed only in pad fields the game does not read (no re-run)
    int max_depth = 0, delay = 0, limit = 0;
    bool correction_pending = false; // a misprediction waits for its resim (next frame)
    double rtt_ms = 0;
};
bool ResimNet(ResimNetInfo* out);
/// Resim mode, every checksum taken (boundary thread): the per-item fight-state hashes of run frame `frame`, kept in
/// the match files' ring when JSTARS_NETPLAY_DESYNC_ITEMS > 0 (tester profile) and written only on a desync.
void RecordFightItems(Netcore::Frame frame, const std::vector<u64>& hashes);
/// Resim mode, every Run handed to the guest (after the driver's requests): the frame-derived clock follows the
/// session frame; first runs also get the movie window, and in lockstep (no prediction) the load gate.
void OnResimRun(Netcore::Frame frame, bool resim, bool predicting);
/// Resim mode, right after OnResimRun once the frame's pad reader is known (`reader` 0/1 = player 1/2): the
/// frame-paced audio step (audio_gate.h; re-runs consume their budget muted) and, on first runs, the host effects
/// held during re-runs (host_effects.h).
void OnResimAudio(Netcore::Frame frame, bool resim, bool predicting, int reader);
/// Resim mode, while the driver answers Wait: sleeps until a datagram arrives from the other PC or ~2 ms passed
/// (JSTARS_NETPLAY_EVENT_WAIT=0: a plain 1 ms sleep, the old behaviour). Counted in the latency stats line.
void WaitForRemote();
/// Tester stats while a match runs (frames ahead, rewinds per minute, depth, stalls, kbps, ping, jitter): for the
/// overlay's netplay strip. False when no session runs. Any thread.
bool GetNetStats(NetStats* out);
/// The same as one short line ("ahead +0.3 f | 4.1 rewinds/min | ..."); empty when no session runs.
std::string NetStatsLine();

/// Resim mode, session replay: every run handed to the guest (first runs and re-runs; `rewound` = the first re-run
/// of a rewind from `was_at`), `reader` = whose pad this frame's read is.
void TraceRun(Netcore::Frame frame, const Netcore::InputFrame& in, bool resim, int reader, bool rewound,
              Netcore::Frame was_at);
/// Time the boundary hook spent inside a boundary (`waited` = for the other PC): not a hitch.
void NoteHeld(s64 us, bool waited);
/// A phase line for the event log and the replay (prediction on / draining / lockstep).
void TraceNote(const char* ev, const std::string& text);

} // namespace JStars::Net::GameLink
