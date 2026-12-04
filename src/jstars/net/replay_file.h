// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// replay_file.h -- the session replay (replay.jrp): every frame boundary's confirmed inputs of both players, written
// while the match runs, so a tester's session can be played again offline on another PC (JSTARS_REPLAY, game_link.cpp)
// and its fight-state checksums compared frame by frame. Standard library only (host-tested in
// tests/replay_file_test.cpp); the emulator glue is in game_link.cpp and resim_link.cpp.
//
// Where: <user>/jstars/sessions/<session_id>-<side>/replay.jrp (JSTARS_REPLAY_DIR overrides the folder). Written as
// replay.jrp.part and renamed when the session ends; a crash leaves the .part, which reads back up to its last whole
// block. The events log (event_log.h) sits next to it.
//
// ---- format v1 (little-endian; varu = unsigned LEB128) -----------------------------------------------------------
//   file   := "JSRP" | u16 version (1) | u16 flags (0) | u32 header_len | header | u32 crc32(header) | block*
//   header := field* ; field := u8 key | varu len | bytes   (unknown keys are skipped; see HeaderKey)
//   block  := u32 sync "JBLK" | u32 seq | u32 raw_len | u32 stored_len | u8 codec (0) | u8[3] 0 | u32 crc32(stored)
//             | stored (= raw_len bytes of records; codec 0 = as is)
//   record := u8 type | varu len | body   (unknown types are skipped by length)
//     1 frames:   varu first | varu count | count x frame
//                 frame := u8 mask | [8 bytes p1 Input8] | [8 bytes p2 Input8] | [12 bytes LocalRaw]
//                 mask bit 0/1: p1/p2 input follows (else: same as the previous frame of this block)
//                      bit 2:   local raw pad follows (else: same as the previous frame of this block)
//                      bit 3:   local prediction miss (this PC ran the frame first with another remote input)
//                      bits 4-5: the pad read at the boundary (0 unknown, 1 = pad 1, 2 = pad 2, 3 = other)
//                      bit 6:   no local raw pad on this frame
//                      bit 7:   the frame's first run was predicted (resim phase on: no load gate), when the header's
//                               FrameFlags has kFrameFlagPredicting (older files: derived from the phase events)
//                 The first frame of every block carries every field, so a block decodes on its own.
//     2 checksum: varu frame | u8 kind | u64 value | u8 n | n x u64 part hashes      (state right after `frame`)
//     3 rewind:   varu from | varu to | varu depth | u8 cause | u8 player (0xFF unknown) | u8 fields (FieldBit)
//                 | varu wrong + 1 (the first frame whose input was predicted wrong; 0 = unknown)
//     4 seed:     varu frame | u8 item | varu n | n bytes            (start-state sync payload, delay-based mode)
//     5 event:    varu frame | u8 kind | varu n | n bytes text        (voice agreement, phases, handshake, notes)
//     6 end:      varu frame | u8 code | varu n | reason | varu m | message   (written once, last)
// Blocks are written (and flushed to the OS) every `flush_frames` frames and before the end; each holds whole
// records, so a torn tail or a damaged block costs only that block (the reader scans on to the next "JBLK").
//
// Never in the file: addresses, file paths, the join code, the eboot hash, memory. Only inputs, checksums and settings.
#pragma once

#include <array>
#include <cstdint>
#include <fstream>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "jstars/netcore/types.h"

namespace JStars::Net::Replay {

inline constexpr uint8_t kMagic[4] = {'J', 'S', 'R', 'P'};
inline constexpr uint16_t kVersion = 1;
inline constexpr uint32_t kBlockSync = 0x4B4C424Au; // bytes "JBLK"
inline constexpr size_t kBlockHeaderBytes = 24;
inline constexpr uint32_t kMaxBlockBytes = 4u << 20;   // a reader refuses larger blocks
inline constexpr uint32_t kMaxHeaderBytes = 64u << 10;
inline constexpr int kPlayers = 2;                     // 1v1; Header::players says so too
inline constexpr const char* kFileName = "replay.jrp";
inline constexpr const char* kTitleId = "CUSA01593";

using EnvList = std::vector<std::pair<std::string, std::string>>;

enum class HeaderKey : uint8_t {
    BuildLabel = 1,   // str
    BuildId = 2,      // u64 (FNV of the source revision; the handshake's build word)
    Mode = 3,         // str "base" / "enhanced"
    Side = 4,         // str "host" / "join" / "local"
    SessionId = 5,    // u64 (the join code's session nonce; random offline)
    Title = 6,        // str
    GameVersion = 7,  // u32 (102)
    ConfigText = 8,   // str (handshake config words)
    ConfigDigest = 9, // u64
    Env = 10,         // str "KEY=value\n" lines: the recorded switches (CaptureEnv)
    EpochUs = 11,     // u64 in-game wall clock epoch (DetTime::WallEpochUs; 0 = real clock)
    Window = 12,      // u32 prediction window (0 = delay-based)
    Players = 13,     // u8
    LocalPlayer = 14, // u8 (0 = player 1)
    CheckEvery = 15,  // u32 frames between recorded checksums
    ClockAtStart = 16,// u64 frame clock value at session frame 0 (= frame + 1 normally)
    Netplay = 17,     // u8 1 = netplay session, 0 = offline recording
    Created = 18,     // str UTC "YYYY-MM-DDTHH:MM:SSZ"
    FightState = 19,  // str fight-state list label ("builtin-v102-xxxxxxxx")
    SeedListHash = 20,// u64 start-state sync item list hash (delay-based)
    Boundary = 21,    // str frame boundary rule ("per-read")
    FlushFrames = 22, // u32
    Det = 23,         // str effective determinism switches ("det_time=1 load_sync=1 ...", for people)
    // Start conditions (the player sets or checks them; absent in files of the first builds):
    PadUsers = 24,    // u8 users logged in (pads the game can open) at the first boundary; 2 for a 2P match
    SaveDigest = 25,  // u64 DigestSaves() of the game's save data at the first boundary (present = recorded)
    SaveFiles = 26,   // u32 files in that save data
    FrameFlags = 27,  // u32 kFrameFlag* (what the frame mask's optional bits mean in this file)
};

inline constexpr uint32_t kFrameFlagPredicting = 1; // frame mask bit 7 is recorded

enum class RecordType : uint8_t { Frames = 1, Checksum = 2, Rewind = 3, Seed = 4, Event = 5, End = 6 };

// Which checksum a record holds. Both hash the fight-state items (Rewind::FightHashes) the same way the resim driver
// does (Netcore::HashBytes over the item hashes; parts = Driver::FoldRegions).
enum class CheckKind : uint8_t {
    Session = 0, // resim mode: the session's finalized checksum (driver Checksum request, confirmed inputs only)
    Fight = 1,   // delay-based / offline: hashed at the boundary after the frame ran
};

enum class RewindCause : uint8_t { Unknown = 0, Misprediction = 1 };

// Fields of an Input8 that differed (rewind records: which part of the remote input was predicted wrong).
enum FieldBit : uint8_t {
    kFieldButtons = 1, kFieldLx = 2, kFieldLy = 4, kFieldRx = 8, kFieldRy = 16, kFieldFlags = 32, kFieldAux = 64,
};
uint8_t DiffFields(const Netcore::Input8& a, const Netcore::Input8& b);
std::string FieldNames(uint8_t fields); // "buttons+lx"

enum class EventKind : uint8_t {
    Note = 0, Voice = 1, Phase = 2, Desync = 3, Handshake = 4, Audio = 5, Cap = 6, Gap = 7,
};
const char* EventKindName(uint8_t k);

// The local pad as read, including what netplay does not send (upper button bits such as the touch pad click,
// analog triggers, touch count, connection).
struct LocalRaw {
    uint32_t buttons = 0;
    uint8_t lx = 128, ly = 128, rx = 128, ry = 128;
    uint8_t l2 = 0, r2 = 0;
    uint8_t touch = 0;
    uint8_t flags = 0; // bit 0 connected
    static constexpr size_t kBytes = 12;
    void ToBytes(uint8_t out[kBytes]) const;
    static LocalRaw FromBytes(const uint8_t in[kBytes]);
    friend bool operator==(const LocalRaw&, const LocalRaw&) = default;
};

struct Header {
    uint16_t version = kVersion;
    std::string build_label, mode, side, title = kTitleId, config_text, created, fightstate, boundary = "per-read";
    std::string det;
    uint64_t build_id = 0, session_id = 0, config_digest = 0, seed_list_hash = 0, clock_at_start = 1;
    uint64_t epoch_us = 0;
    uint32_t game_version = 102, window = 0, check_every = 60, flush_frames = 60;
    uint8_t players = kPlayers, local_player = 0, netplay = 1;
    EnvList env;
    // Start conditions (0 / false = not recorded).
    uint8_t pad_users = 0;
    bool has_save = false;
    uint64_t save_digest = 0;
    uint32_t save_files = 0;
    uint32_t frame_flags = 0;
};

struct FrameRec {
    Netcore::Frame frame = 0;
    Netcore::InputFrame in{};   // [0] = player 1, [1] = player 2 (confirmed)
    int8_t reader = -1;         // pad read at this boundary: 0 / 1, -1 unknown, 2 other
    bool has_local = false;
    LocalRaw local{};
    bool miss = false;
    bool predicting = false;    // first run in the resim phase (live: no load gate on this frame)
};
struct ChecksumRec {
    Netcore::Frame frame = 0;
    uint8_t kind = 0;
    uint64_t value = 0;
    std::vector<uint64_t> parts;
};
struct RewindRec {
    Netcore::Frame from = 0, to = 0; // from: the newest frame run before the rewind; to: the frame run again first
    int depth = 0;
    uint8_t cause = 0;
    uint8_t player = 0xFF;
    uint8_t fields = 0;
    Netcore::Frame wrong = Netcore::kNoFrame; // first frame of the re-run whose input changed (to <= wrong <= from)
};
struct SeedRec {
    Netcore::Frame frame = 0;
    uint8_t item = 0;
    std::vector<uint8_t> bytes;
};
struct EventRec {
    Netcore::Frame frame = 0;
    uint8_t kind = 0;
    std::string text;
};
struct EndRec {
    Netcore::Frame frame = 0;
    uint8_t code = 0;     // EndKind of host_loop.h (0 = still running when the game closed)
    std::string reason;   // EndKindName
    std::string message;  // the plain line shown to the player
};

// ---- encoding helpers (also for the tools' tests) ----
uint32_t Crc32(const uint8_t* p, size_t n, uint32_t crc = 0);
void PutVaru(std::vector<uint8_t>& o, uint64_t v);
bool GetVaru(const uint8_t*& p, const uint8_t* end, uint64_t& v);
std::vector<uint8_t> EncodeHeader(const Header& h);   // magic .. crc (the file's first bytes)

// ---- writer ----
struct WriterOptions {
    uint32_t flush_frames = 60;          // a block every N frames (2 s of 2P boundaries)
    uint64_t max_bytes = 32ull << 20;    // file cap: frames stop (one Cap event) past it; checksums/end still go in
};

class Writer {
public:
    Writer() = default;
    ~Writer();
    Writer(const Writer&) = delete;
    Writer& operator=(const Writer&) = delete;

    /// Creates `dir` and <dir>/replay.jrp.part, writes the header. False (and *err) when the file can't be made.
    bool Open(const std::string& dir, const Header& h, const WriterOptions& o, std::string* err = nullptr);
    bool IsOpen() const;

    /// Frames in order; a frame not above the last one is ignored. A gap starts a new frames record.
    void AddFrame(const FrameRec& f);
    void AddChecksum(const ChecksumRec& c);
    void AddRewind(const RewindRec& r);
    void AddSeed(const SeedRec& s);
    void AddEvent(const EventRec& e);
    /// Writes the pending block now (to the OS).
    void Flush();
    /// The end record, a final flush, then replay.jrp.part -> replay.jrp. Once; later calls do nothing.
    bool Finish(const EndRec& e, std::string* err = nullptr);
    /// Close without an end record and without renaming (the .part stays, as after a crash). Tests.
    void Abandon();

    Netcore::Frame LastFrame() const;
    uint64_t BytesWritten() const;
    uint64_t FramesWritten() const;
    std::string PartPath() const;
    std::string FinalPath() const;
    bool Finished() const;

private:
    void PutRecord(RecordType t, const std::vector<uint8_t>& body);
    void CloseFrames();
    void FlushLocked();
    mutable std::mutex m_;
    std::ofstream out_;
    bool open_ = false, finished_ = false, capped_ = false;
    WriterOptions opt_{};
    std::string dir_, part_, final_;
    std::vector<uint8_t> blk_;     // records of the pending block
    std::vector<uint8_t> frames_;  // body of the open frames record (without its first/count prefix)
    Netcore::Frame run_first_ = Netcore::kNoFrame, last_ = Netcore::kNoFrame;
    uint32_t run_count_ = 0, frames_in_block_ = 0, seq_ = 0;
    bool block_has_prev_ = false;  // delta state valid (false at block start)
    Netcore::InputFrame prev_in_{};
    LocalRaw prev_local_{};
    bool prev_has_local_ = false;
    uint64_t bytes_ = 0, frames_total_ = 0;
};

// ---- reader ----
struct Parsed {
    Header header;
    std::vector<FrameRec> frames;          // file order (ascending frames; gaps possible)
    std::vector<ChecksumRec> checksums;
    std::vector<RewindRec> rewinds;
    std::vector<SeedRec> seeds;
    std::vector<EventRec> events;
    std::optional<EndRec> end;
    uint32_t blocks_ok = 0, blocks_bad = 0, seq_gaps = 0;
    uint64_t bytes_skipped = 0;
    bool truncated = false;                // the file ends inside a block (a .part after a crash)
    std::vector<std::pair<Netcore::Frame, Netcore::Frame>> frame_gaps; // missing frame ranges [a, b]
    const FrameRec* Find(Netcore::Frame f) const;
};

/// False only when the header can't be read (bad magic, version, length or CRC). Damaged / torn blocks are skipped
/// and counted.
bool Parse(std::span<const uint8_t> data, Parsed& out, std::string* err = nullptr);
bool ReadFile(const std::string& path, Parsed& out, std::string* err = nullptr);

// ---- the player's view: inputs and checksums frame by frame ----
class Feed {
public:
    /// Checksums of `kind` are compared (the kind the replay runs: Session for resim recordings, Fight otherwise).
    Feed(const Parsed& p, CheckKind kind);
    /// Next frame to run. False at the end of the recording or at a gap (Stopped() says which).
    bool Next(Netcore::Frame& f, Netcore::InputFrame& in);
    /// Resim replay (a RequestSource over the feed): the next frame's requests, Advance(f) and, when a checksum of f
    /// was recorded, Checksum(f) (it runs at the next boundary). False when the recording ends or has a gap.
    bool NextRequests(std::vector<Netcore::Request>& out);
    /// Inputs of a frame already handed out (or any recorded frame); false if not recorded.
    bool InputsOf(Netcore::Frame f, Netcore::InputFrame& in) const;
    /// Whether a checksum of frame `f` (state right after f) was recorded.
    bool Expects(Netcore::Frame f) const;
    /// Compares a replayed checksum; returns false on a mismatch (the first one is kept).
    bool Compare(Netcore::Frame f, uint64_t value, std::span<const uint64_t> parts);
    /// Recorded seeds of frame `f` (delay-based start-state sync).
    std::vector<const SeedRec*> SeedsAt(Netcore::Frame f) const;
    /// Whether frame `f` first ran predicted in the recording (the live run skipped the load gate there). From the
    /// frame flag (kFrameFlagPredicting) or, in older files, from the phase events ("prediction on" .. "lockstep").
    bool PredictingAt(Netcore::Frame f) const;
    /// The pad read at the boundary of recorded frame `f`: 0 / 1, 2 other, -1 unknown or not recorded.
    int ReaderOf(Netcore::Frame f) const;
    /// The pad the replay read at the boundary of `f` against the recorded one. False on a difference (the first one
    /// is kept): the game reads its pads in another order, so it is already on another path (e.g. one user logged in
    /// where the recording had two). Unknown readers are not compared.
    bool CompareReader(Netcore::Frame f, int reader);
    int ReadersCompared() const { return readers_compared_; }
    int ReaderMismatches() const { return reader_mismatches_; }
    Netcore::Frame FirstReaderMismatch() const { return first_reader_frame_; }
    int FirstReaderExpected() const { return first_reader_expected_; }
    int FirstReaderActual() const { return first_reader_actual_; }

    enum class Stop : uint8_t { No, End, Gap };
    Stop Stopped() const { return stop_; }
    Netcore::Frame LastFrame() const;     // newest recorded frame
    Netcore::Frame Played() const { return played_; } // frames handed out
    int Expected() const { return int(checks_.size()); }
    int Compared() const { return compared_; }
    int Mismatches() const { return mismatches_; }
    Netcore::Frame FirstMismatch() const { return first_mismatch_; }
    int FirstMismatchPart() const { return first_part_; }
    uint64_t FirstExpected() const { return first_expected_; }
    uint64_t FirstActual() const { return first_actual_; }

private:
    const Parsed& p_;
    CheckKind kind_;
    size_t next_ = 0;
    Netcore::Frame played_ = 0;
    Stop stop_ = Stop::No;
    std::vector<std::pair<Netcore::Frame, const ChecksumRec*>> checks_; // sorted by frame
    int compared_ = 0, mismatches_ = 0, first_part_ = -1;
    Netcore::Frame first_mismatch_ = Netcore::kNoFrame;
    uint64_t first_expected_ = 0, first_actual_ = 0;
    std::vector<std::pair<Netcore::Frame, bool>> phases_; // older files: (event frame, predicting after it)
    int readers_compared_ = 0, reader_mismatches_ = 0, first_reader_expected_ = -1, first_reader_actual_ = -1;
    Netcore::Frame first_reader_frame_ = Netcore::kNoFrame;
};

// ---- switches: what goes into the header, what the player sets back ----
/// True for a variable the recorder keeps: JSTARS_MODE, JSTARS_FIGHTSTATE and JSTARS_NETPLAY_* except identity,
/// network, path and diagnostic ones (host/bind address, session, join code file, test impairment, dumps, traces).
bool RecordedKey(const std::string& name);
/// The variables to record from `all` (name, value) pairs, sorted. A value that looks like a file path becomes
/// "<path>" (never set back). `netplay` false (offline): the netplay-only switches are written as their effective
/// value off ("0"), so a replay under the netplay code path runs them off too.
EnvList CaptureEnv(const EnvList& all, bool netplay);
/// What the player does to the environment before anything reads it: (name, value) to set, value "" = unset.
/// Every recorded key of `current` that the recording does not name is unset; the recording's values are set (except
/// "<path>" values); JSTARS_NETPLAY=replay last.
/// `pad_users` > 0: JSTARS_PAD_USERS=<n> too (PadUsersFor), so the replay logs in as many users as the recording had.
EnvList PlanReplayEnv(const Header& h, const EnvList& current, int pad_users = 0);
/// The users (pads) the recording had: the header's PadUsers, else (older files) the highest pad read at a boundary
/// + 1 (a 2P match reads pad 2 every other boundary). 0 when unknown.
int PadUsersFor(const Parsed& p);

/// The game's save data under `home_dir` (<home>/<user id>/savedata/<title>/..., every user folder): FNV-1a over the
/// sorted relative paths, sizes and contents. Equal digests = the same save data. `files` = 0 and digest 0 when there
/// is none. Reads at most `max_bytes` of content (the rest counts by size only).
struct SaveDigestInfo {
    uint64_t digest = 0;
    uint32_t files = 0;
    uint64_t bytes = 0;
};
SaveDigestInfo DigestSaves(const std::string& home_dir, const std::string& title = kTitleId,
                           uint64_t max_bytes = 64ull << 20);
std::string EnvText(const EnvList& e);
EnvList ParseEnvText(const std::string& text);

/// <user_dir>/jstars/sessions/<16 hex>-<side> (or `override_dir` when not empty).
std::string SessionDir(const std::string& override_dir, const std::string& user_dir, uint64_t session_id,
                       const std::string& side);
std::string Hex16(uint64_t v);

/// The player's verdict as JSON (replay_result.json; Replay-Session.ps1 reads it).
struct ResultFacts {
    std::string file;      // the replay's file name only
    std::string status;    // "ok" / "mismatch" / "gap" / "ended" / "error"
    std::string note;
    std::string first_parts; // fight items behind the first differing part
    uint64_t frames_run = 0;
    // Start conditions against the recording: "same", "different (...)" or "not recorded".
    std::string save_check, users_check, det_check;
};
std::string ResultJson(const Parsed& p, const Feed& f, const ResultFacts& r);

} // namespace JStars::Net::Replay
