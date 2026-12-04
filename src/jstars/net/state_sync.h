// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// state_sync.h -- start-state sync and the periodic sync check of the delay-based netplay link. Pure logic (guest memory,
// clock, transport and log are injected), so it runs the same in host tests and in the emulator. fmt-free on purpose.
//
// Why: two linked copies run frame-locked with identical inputs, yet some game state is not driven by inputs (the
// global RNG is seeded per boot). The host's copy of such state is written into the joiner's guest memory at a frame
// boundary both PCs agree on, before either runs that frame.
//
// Items: a list of "name chain size [seed|check]" (the JSTARS_M0_HASH spec syntax: "<module>+0x<off>" or "0x<abs>",
// then "->off" hops that each read a u64 pointer and add off). Seed items are copied host -> joiner; every item
// (seed or check) is hashed by the sync check.
//
// Seed rule (symmetric, no extra round trip per frame): at every boundary before frame F both PCs resolve every seed
// item. An item whose chain resolves for the first time, or resolves to a new address, is an "event". A boundary with
// at least one event gets the next sequence number n (1, 2, ...), counted independently on each PC.
//   host:   sends Seed{n, F, bytes of the event items, hash}; resends every 100 ms until the joiner acks n. Runs F.
//   joiner: holds frame F (AtBoundary returns Hold, HostLoop turns that into Wait) until Seed n is here, writes the
//           bytes into its own guest memory, then runs F. A seed whose frame differs from F is still applied and logged
//           as a frame mismatch (the setups already differ). No seed after seed_wait_ms: logged, F runs unsynced.
// The first linked boundary counts as "first resolve" for everything that already resolves there.
//
// Sync check (every check_interval frames, at the boundary before F, after any seed was applied): both PCs hash every
// item, send {F, resolved mask, hashes} (each packet carries the newest reports that fit, and the newest is resent
// every 500 ms), and compare as soon as both reports for F are known. Logged: "desync at frame F: <part>" for the
// first mismatching frame (all mismatching parts named), then once per part the first time that part mismatches.
// Log only: ending the match is the session checksum's job.
//
// Packets start with 'J','S' (netcore 'J','N', handshake 'J','H'), then version, type, session nonce.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jstars/netcore/transport.h"

namespace JStars::Net {

inline constexpr uint16_t kSyncMagic = 0x534A; // bytes 'J','S'
inline constexpr uint8_t kSyncVersion = 1;
inline constexpr size_t kMaxSyncItems = 64;      // resolved mask is a u64
inline constexpr size_t kMaxSyncName = 31;
inline constexpr uint32_t kMaxSeedItemBytes = 512;
inline constexpr uint32_t kMaxSeedBytes = 1024;  // all seed items together (one datagram)
inline constexpr size_t kMaxSeedEntries = 16;
inline constexpr uint32_t kMaxCheckItemBytes = 16u << 20;
inline constexpr size_t kSyncPacketCap = 1200;

struct SyncItem {
    std::string name;
    std::string chain;
    uint32_t size = 0;
    bool seed = false; // false: sync check only
};

// ---- chains ----
struct Chain {
    std::string module;            // empty: base is absolute
    uint64_t base = 0;             // offset into the module, or the absolute address
    std::vector<uint64_t> offsets; // one per "->" hop
};
bool ParseChain(std::string_view text, Chain& out);

struct GuestAccess {
    std::function<bool(const std::string& module, uint64_t& base)> module_base; // required for module chains
    std::function<bool(uint64_t addr, void* dst, size_t n)> read;                // false: not readable
    std::function<bool(uint64_t addr, const void* src, size_t n)> write;         // false: not writable
};
// Same semantics as the M0 hash list: a hop reading a null pointer fails.
bool ResolveChain(const Chain& c, const GuestAccess& g, uint64_t& addr);

// ---- item lists ----
// '#' comments and blank lines skipped. Errors name the line. Limits: kMaxSyncItems items, names <= 31 printable
// characters, seed items <= kMaxSeedItemBytes each and kMaxSeedBytes together, check items <= kMaxCheckItemBytes.
bool ParseItemList(std::string_view text, std::vector<SyncItem>& out, std::string& err);
// Appends `more` as check-only items, skipping names already present; stops at kMaxSyncItems. Returns how many.
size_t AppendCheckItems(std::vector<SyncItem>& items, const std::vector<SyncItem>& more);
// v1.02 (CUSA01593): the global RNG (seed), the fight timer and the 9 fighters' transform/status parts (check).
std::vector<SyncItem> DefaultItemsV102();
const char* DefaultItemsV102Text();
uint64_t ItemListHash(const std::vector<SyncItem>& items);

// ---- packets ----
enum class SyncPacket : uint8_t { Seed = 1, SeedAck = 2, Check = 3 };

bool IsSyncPacket(const uint8_t* p, size_t n);

struct SeedEntry {
    uint8_t item = 0;
    std::vector<uint8_t> bytes;
};
struct SeedMsg {
    uint32_t seq = 0;
    int32_t frame = 0;
    uint64_t list_hash = 0;
    std::vector<SeedEntry> entries;
    uint64_t hash = 0; // SeedHash(): seq, frame, list hash, entries
};
uint64_t SeedHash(const SeedMsg& m);
size_t EncodeSeed(uint64_t nonce, const SeedMsg& m, uint8_t* buf, size_t cap);
// False on a malformed packet or when the carried hash does not match the content.
bool DecodeSeed(std::span<const uint8_t> data, uint64_t& nonce, SeedMsg& out);
size_t EncodeSeedAck(uint64_t nonce, uint32_t seq, uint8_t* buf, size_t cap);
bool DecodeSeedAck(std::span<const uint8_t> data, uint64_t& nonce, uint32_t& seq);

struct CheckReport {
    int32_t frame = 0;
    uint64_t resolved = 0;         // bit i: item i resolved
    std::vector<uint64_t> hashes;  // one per item (0 when unresolved)
};
// Writes as many of `reports` (newest last) as fit, newest first. Returns the size (0 if not even one fits).
size_t EncodeCheck(uint64_t nonce, uint64_t list_hash, std::span<const CheckReport> reports, uint8_t* buf, size_t cap);
bool DecodeCheck(std::span<const uint8_t> data, uint64_t& nonce, uint64_t& list_hash, std::vector<CheckReport>& out);

// ---- the sync ----
struct StateSyncConfig {
    bool host = true;
    uint64_t nonce = 0;         // session nonce (from the join code)
    int peer_address = 1;
    std::vector<SyncItem> items;
    int check_interval = 60;    // frames; 0 = no sync check
    int seed_wait_ms = 5000;    // joiner: longest hold for one seed
    int resend_ms = 100;        // host: seed resend until acked
    int check_resend_ms = 500;  // newest check report resend
};

enum class Gate : uint8_t { Proceed, Hold };

struct StateSyncStats {
    uint32_t events = 0;          // boundaries with at least one seed event (this PC's sequence)
    uint32_t seeds_sent = 0;      // host: distinct seeds
    uint32_t seed_packets = 0;    // host: incl. resends
    uint32_t seeds_acked = 0;     // host
    uint32_t seeds_received = 0;  // joiner: distinct seeds
    uint32_t seeds_applied = 0;   // joiner
    uint32_t seed_frame_mismatches = 0;
    uint32_t seed_timeouts = 0;
    uint32_t seed_rejects = 0;    // bad hash, other item list, unresolvable here, size mismatch, write failed
    uint32_t holds = 0;           // AtBoundary calls answered Hold
    uint32_t checks_local = 0;
    uint32_t checks_compared = 0;
    uint32_t checks_ok = 0;
    uint32_t check_mismatches = 0;
    int32_t first_desync_frame = -1;
    std::string first_desync_parts; // "st0, st1, ..."
    bool list_mismatch = false;
};

class StateSync {
public:
    enum class Level : uint8_t { Info, Warning, Error };
    using LogFn = std::function<void(Level, const std::string&)>;

    StateSync(StateSyncConfig cfg, Netcore::Transport& transport, GuestAccess guest, LogFn log);

    // At the boundary right before `frame` runs (guest state = after frame - 1). While it answers Hold, call it again
    // with the same frame (state unchanged) until Proceed; detection and the check run once per frame.
    Gate AtBoundary(int32_t frame, int64_t now_us);
    // A 'J','S' datagram from the other PC.
    void OnPacket(const uint8_t* p, size_t n, int64_t now_us);
    // Resends (seed until acked, newest check report).
    void Poll(int64_t now_us);

    // Every seed item this PC sent (host) or wrote into its guest memory (joiner), with the frame it runs before: the
    // session replay records them so an offline replay can write the same bytes at the same frame.
    using SeedObserver = std::function<void(int32_t frame, uint8_t item, const std::vector<uint8_t>& bytes, bool sent)>;
    void SetSeedObserver(SeedObserver fn) { seed_observer_ = std::move(fn); }

    const StateSyncStats& Stats() const { return stats_; }
    const std::vector<SyncItem>& Items() const { return cfg_.items; }
    bool Holding() const { return waiting_seq_ != 0; }
    // Per item: first frame its hash differed (-1 never).
    const std::vector<int32_t>& FirstMismatch() const { return part_first_; }
    // Hex of up to `max` bytes ("3c573e30 41687edd ..." in 4-byte groups).
    static std::string Hex(const uint8_t* p, size_t n, size_t max = 32);

private:
    struct ItemState {
        Chain chain;
        bool parsed = false;
        bool resolved = false;
        uint64_t addr = 0;
    };
    void Log(Level l, const std::string& s) const;
    void Detect(int32_t frame, int64_t now_us);
    bool ApplySeed(const SeedMsg& m, int32_t frame);
    void RunCheck(int32_t frame, int64_t now_us);
    void SendCheck(int64_t now_us);
    void Compare();
    void Send(const uint8_t* p, size_t n);

    StateSyncConfig cfg_;
    Netcore::Transport& tr_;
    GuestAccess guest_;
    LogFn log_;
    uint64_t list_hash_ = 0;
    std::vector<ItemState> st_;
    int32_t cur_frame_ = INT32_MIN;
    bool first_boundary_ = true;
    bool check_due_ = false;
    uint32_t seq_ = 0;
    // host
    std::map<uint32_t, SeedMsg> unacked_;
    int64_t last_resend_us_ = 0;
    // joiner
    uint32_t waiting_seq_ = 0;
    int32_t waiting_frame_ = 0;
    int64_t wait_start_us_ = 0;
    std::map<uint32_t, SeedMsg> inbox_;
    uint32_t applied_upto_ = 0; // highest seq applied or given up on
    // check
    std::map<int32_t, CheckReport> local_, remote_;
    int32_t last_compared_ = INT32_MIN;
    int64_t last_check_send_us_ = 0;
    std::vector<int32_t> part_first_;
    bool warned_list_ = false;
    std::vector<uint8_t> buf_;
    StateSyncStats stats_;
    SeedObserver seed_observer_;
};

} // namespace JStars::Net
