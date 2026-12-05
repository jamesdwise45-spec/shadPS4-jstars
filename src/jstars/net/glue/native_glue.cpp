// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// native_glue.cpp -- see native_glue.h. ACTIVE (JSTARS_NETPLAY_NATIVE_SCREEN=1, the solo screen, or
// JSTARS_NETPLAY_NATIVE_ONLINE=1): single view in Free Battle 2P (the per-PC ranges and the ownership check,
// SoloBoundary). PARKED (only with JSTARS_NETPLAY_NATIVE_TAKEOVER=1 as well): the Online Battle takeover
// (TakeoverBoundary and everything it calls). The takeover follows the owner's earlier project (jsp_net_native_fight: arm
// the share pad words so the game's own queue and stall check stand still, replace the pad take, check that this PC's
// pad drives its own fighter), ported to the PS4 eboot (addresses: native_addresses.h).

#include "jstars/net/readable_cache.h"
#include "jstars/net/glue/native_glue.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <fmt/format.h>
#include "common/logging/log.h"
#include "common/singleton.h"
#include "core/linker.h"
#include "jstars/m0/fight_root.h"
#include "jstars/m0/m0_internal.h"
#include "jstars/m0/safe_copy.h"
#include "jstars/net/native_addresses.h"
#include "jstars/net/native_local.h"
#include "jstars/net/native_online.h"
#include "jstars/net/native_patch.h"
#include "jstars/net/netplay_profile.h"
#include "jstars/net/state_sync.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace JStars::Net::NativeGlue {

namespace NA = NativeAddr;
namespace NO = NativeOnline;
namespace NL = NativeLocal;
namespace NP = NativePatch;

namespace {

// ---- guest memory (guest address == host address) -----------------------------------------------------------------

#ifdef _WIN32
bool HostAccessible(u64 addr, u64 size, bool write) {
    while (size != 0) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (ReadableCache::Query(addr, &mbi) == 0 || mbi.State != MEM_COMMIT ||
            (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) {
            return false;
        }
        const DWORD p = mbi.Protect & 0xFF;
        const bool readable = p == PAGE_READONLY || p == PAGE_READWRITE || p == PAGE_WRITECOPY ||
                              p == PAGE_EXECUTE_READ || p == PAGE_EXECUTE_READWRITE || p == PAGE_EXECUTE_WRITECOPY;
        const bool writable = p == PAGE_READWRITE || p == PAGE_EXECUTE_READWRITE;
        if (!(write ? writable : readable)) {
            return false;
        }
        const u64 end = reinterpret_cast<u64>(mbi.BaseAddress) + mbi.RegionSize;
        const u64 n = std::min<u64>(end - addr, size);
        addr += n;
        size -= n;
    }
    return true;
}
#endif

#ifdef _WIN32
// Readable host regions seen since the last boundary (VirtualQuery is slow over the emulator's huge reservation, and
// the controller scan reads hundreds of qwords a frame: uncached it held fights at 7 fps). Cleared every boundary.
struct ReadableRegion {
    u64 lo, hi;
};
thread_local std::vector<ReadableRegion> tl_readable;

bool CachedReadable(u64 addr, u64 n) {
    if (ReadableCache::On()) {
        // kept across frames, dropped by MapEpoch (readable_cache.h): the same answer as a fresh VirtualQuery
        return ReadableCache::Readable(addr, n);
    }
    for (const auto& r : tl_readable) {
        if (addr >= r.lo && addr + n <= r.hi) {
            return true;
        }
    }
    MEMORY_BASIC_INFORMATION mbi{};
    if (ReadableCache::Query(addr, &mbi) == 0 || mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) {
        return false;
    }
    const DWORD p = mbi.Protect & 0xFF;
    const bool readable = p == PAGE_READONLY || p == PAGE_READWRITE || p == PAGE_WRITECOPY || p == PAGE_EXECUTE_READ ||
                          p == PAGE_EXECUTE_READWRITE || p == PAGE_EXECUTE_WRITECOPY;
    const u64 lo = reinterpret_cast<u64>(mbi.BaseAddress);
    const u64 hi = lo + mbi.RegionSize;
    if (!readable || addr + n > hi) {
        return false; // the caller falls back to the uncached path (spans, protected pages)
    }
    if (tl_readable.size() >= 64) {
        tl_readable.erase(tl_readable.begin());
    }
    tl_readable.push_back({lo, hi});
    return true;
}
#endif

void BeginReads() {
#ifdef _WIN32
    tl_readable.clear();
#endif
}

bool Read(u64 addr, void* dst, size_t n) {
    if (addr == 0 || addr + n < addr || !M0::InGuestSpace(addr, n)) {
        return false;
    }
#ifdef _WIN32
    if (CachedReadable(addr, n)) {
        if (M0::SafeCopy(dst, reinterpret_cast<const void*>(addr), n)) {
            return true;
        }
        tl_readable.clear(); // unmapped since it was cached: ask again below
        ReadableCache::Forget();
    }
    if (HostAccessible(addr, n, false)) {
        return M0::SafeCopy(dst, reinterpret_cast<const void*>(addr), n);
    }
#endif
    // protected for tracking (dirty-page hint, GPU pages): the M0 reader knows the backing
    M0::ReadGuest(addr, static_cast<u8*>(dst), n);
    return true;
}

bool Write(u64 addr, const void* src, size_t n) {
#ifdef _WIN32
    if (addr == 0 || addr + n < addr || !M0::InGuestSpace(addr, n) || !HostAccessible(addr, n, true)) {
        return false;
    }
    return M0::SafeWrite(reinterpret_cast<void*>(addr), src, n);
#else
    (void)addr;
    (void)src;
    (void)n;
    return false;
#endif
}

// Code: unprotect, write, restore the protection, flush the instruction cache. A write of up to 8 bytes inside one
// aligned qword goes out as ONE interlocked 8-byte store (the bytes around it re-read and kept), so a thread that
// runs into the entry sees the old or the new instructions, never a mix. Called at a frame boundary on the game's
// main thread (the pad read boundary), the thread that runs the battle mode's update.
bool WriteCode(u64 addr, const void* src, size_t n) {
#ifdef _WIN32
    if (addr == 0 || n == 0 || !M0::InGuestSpace(addr, n)) {
        return false;
    }
    const u64 q = addr & ~u64(7);
    if (addr + n > q + 8) {
        return false; // the patch table only holds writes that fit one aligned qword
    }
    DWORD old = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(q), 8, PAGE_EXECUTE_READWRITE, &old)) {
        return false;
    }
    auto* target = reinterpret_cast<volatile LONG64*>(q);
    LONG64 cur = *target;
    LONG64 next = 0;
    do {
        next = cur;
        std::memcpy(reinterpret_cast<u8*>(&next) + (addr - q), src, n);
    } while (InterlockedCompareExchange64(target, next, cur) != cur && ((cur = *target), true));
    DWORD ignored = 0;
    VirtualProtect(reinterpret_cast<void*>(q), 8, old, &ignored);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(q), 8);
    return true;
#else
    (void)addr;
    (void)src;
    (void)n;
    return false;
#endif
}

bool ModuleBase(const std::string& mod, u64& base) {
    auto* linker = Common::Singleton<Core::Linker>::Instance();
    for (s32 i = 0;; ++i) {
        Core::Module* m = linker->GetModule(i);
        if (m == nullptr) {
            return false;
        }
        if (m->name == mod || m->file.stem().string() == mod || m->file.filename().string() == mod) {
            base = m->GetBaseAddress();
            return true;
        }
    }
}

GuestAccess Access() {
    GuestAccess g;
    g.module_base = [](const std::string& m, uint64_t& b) { return ModuleBase(m, b); };
    g.read = [](uint64_t a, void* d, size_t n) { return Read(a, d, n); };
    g.write = [](uint64_t a, const void* s, size_t n) { return Write(a, s, n); };
    return g;
}

// A chain from native_addresses.h; 0 when empty or not resolvable now.
u64 Resolve(const char* chain) {
    if (chain == nullptr || *chain == '\0') {
        return 0;
    }
    Chain c;
    if (!ParseChain(chain, c)) {
        return 0;
    }
    uint64_t a = 0;
    return ResolveChain(c, Access(), a) ? a : 0;
}

template <class T>
std::optional<T> ReadAt(const char* chain, u64 extra = 0) {
    const u64 a = Resolve(chain);
    T v{};
    if (a == 0 || !Read(a + extra, &v, sizeof v)) {
        return std::nullopt;
    }
    return v;
}

// The scene manager's key as the resim fight clock and no_pause.h read it.
u64 SceneKey(u64 eboot) {
    namespace FR = M0::FightRoot;
    const auto rd = [](uint64_t a, uint64_t* v) {
        *v = 0;
        return Read(a, v, sizeof *v);
    };
    const u64 mgr = FR::Ptr(rd, eboot + FR::kSceneManager);
    if (mgr == 0) {
        return 0;
    }
    u64 id = 0;
    rd(mgr + FR::kSceneId, &id);
    const u64 vt = FR::Ptr(rd, FR::Ptr(rd, mgr + FR::kSceneObject));
    return ((id & 0xFFFFFFFFu) << 32) | (vt >= eboot && vt - eboot < 0x1000000 ? vt - eboot : 0);
}

// ---- state ---------------------------------------------------------------------------------------------------------

struct State {
    NO::SceneGate scene;
    NO::TwoPadSink two;
    std::unique_ptr<NO::SlotBufferSink> slots;
    NO::OwnFacts own;
    bool in_battle = false;
    u64 entered_frame = 0;
    int own_lines = 0;
    // takeover
    NP::Takeover takeover{NA::kPatches, NA::kArmWrites, NO::SettingOn(std::getenv(NO::kEnvUnconfirmed))};
    NP::Gate gate;
    u64 eboot = 0;
    // per-PC ranges
    std::shared_ptr<const NL::RangeSet> ranges = std::make_shared<const NL::RangeSet>();
    NL::Store store;
    u64 generation = 0;
    int refusals_logged = 0;
    bool arm_pending = false, armed_ok = false, can_write = false;
    NO::SlotBufferConfig cfg; // the sink's config at the battle start (re-resolved at the arm)
    int num_players = 2;
    u32 camera = 0; // this PC's camera options (ctrl(me)+0x37c) while armed
    // single view (active)
    NO::SceneGate fight;
    bool solo_in = false;
    u64 solo_entered = 0;
    int solo_lines = 0;
    int range_logs = 0;
    std::string range_text;
    NO::Own solo_own = NO::Own::Unknown;
};

bool TakeoverOn() {
    static const bool on = NO::SettingOn(std::getenv(NO::kEnvTakeover));
    return on;
}

State& Get() {
    static State s;
    return s;
}

NP::CodeAccess Code() {
    NP::CodeAccess c;
    c.read = [](uint64_t a, void* d, size_t n) { return Read(a, d, n); };
    c.write = [](uint64_t a, const void* src, size_t n) { return WriteCode(a, src, n); };
    return c;
}

NP::CodeAccess Data() {
    NP::CodeAccess c;
    c.read = [](uint64_t a, void* d, size_t n) { return Read(a, d, n); };
    c.write = [](uint64_t a, const void* src, size_t n) { return Write(a, src, n); };
    return c;
}

NO::GuestMem Mem() {
    NO::GuestMem m;
    m.read = [](uint64_t a, void* d, size_t n) { return Read(a, d, n); };
    m.write = [](uint64_t a, const void* src, size_t n) { return Write(a, src, n); };
    return m;
}

NO::PlayerTable ReadPlayers() {
    NO::PlayerTable t;
    const u64 base = Resolve(NA::kPlayerTable);
    if (base == 0) {
        return t;
    }
    for (u32 i = 0; i < NA::kPlayerCount && i < u32(NO::kPlayers); ++i) {
        const u64 p = base + u64(i) * NA::kPlayerStride;
        s32 net = -1;
        u16 member = 0;
        if (Read(p + NA::kPlayerNetSlot, &net, sizeof net)) {
            t.net[i] = net;
        }
        if (Read(p + NA::kPlayerMember, &member, sizeof member)) {
            t.member[i] = member;
        }
    }
    return t;
}

// The per-PC ranges this battle: native_addresses.h. Camera / HUD entries go here once run B2 names them.
std::shared_ptr<const NL::RangeSet> LocalItems(const std::vector<NO::Controller>& ctrls, std::string* note) {
    auto set = std::make_shared<NL::RangeSet>();
    if (const u64 v = Resolve(NA::kViewWords); v != 0) {
        set->Add({"viewers+me", v, NA::kViewWordsSize, NL::Mode::SaveLocal});
    } else {
        *note += " viewers/me not resolved;";
    }
    if (const u64 sp = Resolve(NA::kSharePad); sp != 0) {
        set->Add({"share pad words", sp + NA::kSharePadWords, NA::kSharePadWordsSize, NL::Mode::Keep});
    } else {
        *note += " share pad not resolved;";
    }
    for (const auto& c : ctrls) {
        set->Add({"camera options p" + std::to_string(c.player), c.ctrl + NA::kCtrlCamera, 4, NL::Mode::SaveLocal});
    }
    std::string err;
    if (!set->Finalize(&err)) {
        *note += " " + err;
        return std::make_shared<const NL::RangeSet>();
    }
    return set;
}

std::string MaskText(const NO::CommandTable& t) {
    std::string out;
    for (int i = 0; i < NO::kActions; ++i) {
        out += fmt::format("{}{:#x}", i ? " " : "", t.mask[size_t(i)]);
    }
    return out;
}

// The live command table; unknown (no record written) when it does not read or reads all zero (boot not done).
NO::CommandTable ReadCommandTable() {
    NO::CommandTable t;
    const u64 a = Resolve(NA::kCommandTable);
    u32 m[NA::kCommandMasks]{};
    if (a == 0 || !Read(a, m, sizeof m)) {
        LOG_WARNING(Lib_Pad, "jstars native: command table at eboot+0x80935c not readable");
        return t;
    }
    bool any = false, defaults = true;
    for (u32 i = 0; i < NA::kCommandMasks; ++i) {
        t.mask[i] = m[i];
        any = any || m[i] != 0;
        defaults = defaults && m[i] == NA::kDefaultCommandMasks[i];
    }
    t.known = any;
    // The digest both PCs' logs must show alike (the PCs must hold the same config; a battle-start agreement on it
    // belongs to the session start, not to this file).
    u64 digest = 0xcbf29ce484222325ull;
    for (u32 i = 0; i < NA::kCommandMasks; ++i) {
        for (int b = 0; b < 4; ++b) {
            digest = (digest ^ ((m[i] >> (8 * b)) & 0xFF)) * 0x100000001b3ull;
        }
    }
    LOG_INFO(Lib_Pad, "jstars native: command table {} ({}, digest {:016x}): {}", any ? "read" : "EMPTY (not used)",
             defaults ? "the game's defaults" : "differs from the defaults", digest, MaskText(t));
    return t;
}

void SetRanges(State& s, std::shared_ptr<const NL::RangeSet> r) {
    s.ranges = r ? std::move(r) : std::make_shared<const NL::RangeSet>();
    s.store.Clear();
    ++s.generation;
    NL::SetCurrent(s.ranges);
}

// The online mode object is still the one the records belong to (vptr eboot+0x7b8070).
bool ModeOk(const State& s) {
    const u64 mode = Resolve(NA::kModeObject);
    u64 vt = 0;
    return mode != 0 && Read(mode, &vt, sizeof vt) && vt == s.eboot + NA::kOnlineModeVptr;
}

void LogOwnership(State& s, const char* when) {
    if (s.slots) {
        const auto& st = s.slots->GetStats();
        s.own.local_to_slot = st.local_to_slot;
        s.own.local_active = st.local_active;
    }
    // re-read at check time: what me's controller reads now, independent of the map made at the battle start
    const NO::PlayerTable now = ReadPlayers();
    s.own.me_net_now = s.own.me >= 0 && s.own.me < NO::kPlayers ? now.net[size_t(s.own.me)] : -1;
    s.own.me_source = -1;
    for (const auto& c : NO::FindControllers(Mem(), s.eboot)) {
        if (c.player == s.own.me) {
            s.own.me_source = c.source;
        }
    }
    const NO::OwnVerdict v = NO::CheckOwnership(s.own);
    if (v.own == NO::Own::Swapped) {
        LOG_ERROR(Lib_Pad, "jstars native: {} {}", when, v.line);
    } else {
        LOG_INFO(Lib_Pad, "jstars native: {} {}", when, v.line);
    }
}

void Takeover(State& s, bool want) {
    const NP::Gate::Action a = s.gate.Step(want, s.takeover.Any());
    if (a == NP::Gate::Action::Apply) {
        const NP::Result r = s.takeover.Arm(ModeOk(s), s.eboot, Resolve(NA::kSharePad), Code(), Data());
        if (!r.ok) {
            s.gate.NoteRefused();
            LOG_ERROR(Lib_Pad, "jstars native: takeover refused: {}; the game's own netcode keeps running", r.text);
            return;
        }
        LOG_INFO(Lib_Pad, "jstars native: takeover on: {}", r.text);
    } else if (a == NP::Gate::Action::Revert) {
        // the share pad re-resolved now: a freed or replaced one is never written
        const NP::Result r = s.takeover.Disarm(s.eboot, Resolve(NA::kSharePad), Code(), Data());
        LOG_INFO(Lib_Pad, "jstars native: takeover off: {}", r.text);
    }
}

std::string ControllerText(const std::vector<NO::Controller>& cs) {
    std::string t;
    for (const auto& c : cs) {
        t += fmt::format("{}player {} source {} camera {:#x}", t.empty() ? "" : ", ", c.player, c.source, c.camera);
    }
    return t.empty() ? std::string("none found") : t;
}

// While in the battle and not armed yet: arm once the sink can serve every fighter and every human fighter reads the
// online records (source type 2; the online mode sets them up after the scene starts). Gives up after kArmWaitFrames.
constexpr u64 kArmWaitFrames = 300;

void TryArm(State& s, u64 frame) {
    std::string why;
    const auto ctrls = NO::FindControllers(Mem(), s.eboot);
    if (!s.own.map.ok) {
        why = "no slot map (" + s.own.map.why + ")";
    } else if (!s.can_write) {
        why = "the sink cannot write every fighter's record (records or command table not found)";
    } else if (!NO::SourcesOk(s.own.table, ctrls, &why)) {
        // why set
    }
    if (why.empty()) {
        // the record base and the mode object again, right before the arm: the sink writes only into this object
        s.cfg.base = Resolve(NA::kSlotBuffer);
        s.cfg.mode_obj = Resolve(NA::kModeObject);
        if (s.cfg.base == 0 || s.cfg.mode_obj == 0 || s.cfg.base != s.cfg.mode_obj + NA::kModeRecords || !ModeOk(s)) {
            why = "the online mode object is not there (vptr eboot+0x7b8070)";
        }
    }
    if (why.empty()) {
        s.slots = std::make_unique<NO::SlotBufferSink>(s.cfg, Mem(), s.own.local_player, s.num_players, s.own.map);
        s.camera = NO::MyCamera(ctrls, s.own.me);
        std::string note;
        SetRanges(s, LocalItems(ctrls, &note));
        LOG_INFO(Lib_Pad,
                 "jstars native: frame {}: controllers {}; this PC's sticks are sent inverted rx {} ry {} (the input "
                 "sent, recorded and replayed is the post-invert value); per-PC ranges {}{}",
                 frame, ControllerText(ctrls), (s.camera & 1) ? "yes" : "no", (s.camera & 2) ? "yes" : "no",
                 s.ranges->Describe(), note);
        s.arm_pending = false;
        Takeover(s, true);
        s.armed_ok = s.takeover.Armed();
        return;
    }
    if (frame - s.entered_frame >= kArmWaitFrames) {
        s.arm_pending = false;
        s.gate.NoteRefused();
        LOG_ERROR(Lib_Pad, "jstars native: takeover refused after {} frames: {}; controllers {}; the game's own netcode "
                           "keeps running",
                  kArmWaitFrames, why, ControllerText(ctrls));
    }
}

void Enter(State& s, u64 frame, int local_player, int num_players) {
    s.in_battle = true;
    s.entered_frame = frame;
    s.own_lines = 0;
    s.camera = 0;
    s.armed_ok = false;
    NO::OwnFacts f;
    f.local_player = local_player;
    f.me = ReadAt<s32>(NA::kMe).value_or(-1);
    f.view = NA::kViewFighter[0] != '\0' ? ReadAt<s32>(NA::kViewFighter).value_or(-1) : -1;
    f.table = ReadPlayers();
    f.map = NO::MapSlots(f.table, f.me, local_player, num_players);
    // Route B' (ONLINE_BATTLE_MODE_PLAN.md): the flip gives the host member id 1 and the joiner 2
    f.my_member = local_player + 1;
    s.own = f;
    NO::SlotBufferConfig cfg;
    cfg.base = Resolve(NA::kSlotBuffer);
    cfg.count = NA::kSlotCount;
    cfg.mode_obj = Resolve(NA::kModeObject);
    cfg.mode_vptr = s.eboot + NA::kOnlineModeVptr;
    cfg.layout = NO::DefaultLayout();
    // The command masks the online sender uses (live, eboot+0x80935c), the same for every fighter. The camera invert
    // is the sender's (SenderInput), so no per-player option here.
    const NO::CommandTable table = ReadCommandTable();
    for (auto& t : cfg.tables) {
        t = table;
    }
    s.slots = std::make_unique<NO::SlotBufferSink>(cfg, Mem(), local_player, num_players, f.map);
    s.cfg = cfg;
    s.num_players = num_players;
    std::string note;
    SetRanges(s, LocalItems({}, &note));
    s.can_write = cfg.base != 0 && f.map.ok;
    for (int p = 0; p < num_players && p < Netcore::kMaxPlayers; ++p) {
        const int slot = f.map.slot_of_player[size_t(p)];
        s.can_write = s.can_write && slot >= 0 && slot < NO::kSlots && cfg.tables[size_t(slot)].known;
    }
    LOG_INFO(Lib_Pad,
             "jstars native: online battle at frame {}: me {}, net slots {} {} {} {} {} {}, map {}, records {}, "
             "command table {}, per-PC ranges {}{}",
             frame, f.me, f.table.net[0], f.table.net[1], f.table.net[2], f.table.net[3], f.table.net[4],
             f.table.net[5], f.map.ok ? "ok" : "refused (" + f.map.why + ")",
             cfg.base != 0 ? fmt::format("at {:#x}", cfg.base) : std::string("not found"),
             table.known ? "known" : "NOT known (no record written)", s.ranges->Describe(), note);
    LogOwnership(s, "battle start:");
    // The takeover only when the sink can serve every fighter and every human reads the records (TryArm).
    s.gate = NP::Gate{};
    s.arm_pending = true;
    TryArm(s, frame);
}

void Leave(State& s, const char* why) {
    if (!s.in_battle) {
        return;
    }
    LogOwnership(s, why);
    Takeover(s, false);
    s.in_battle = false;
    s.arm_pending = false;
    s.armed_ok = false;
    s.camera = 0;
    SetRanges(s, nullptr);
    // the sink stays (pad 1 keeps serving this PC's own input), without records until the next battle
    if (s.slots) {
        NO::SlotBufferConfig none;
        s.slots = std::make_unique<NO::SlotBufferSink>(none, Mem(), s.own.local_player, 2, s.own.map);
    }
}

} // namespace

bool On() {
    static const bool screen = Profile::SoloScreen();
    return NO::Enabled() || screen;
}

namespace {

// ---- single view (active) ------------------------------------------------------------------------------------------

// The first human (role != 3, control 1) in team `team`'s list, or -1 (the solo screen's own pick, solo_screen.cpp).
int TeamHuman(int team) {
    const u64 lists = Resolve(NA::kTeamLists);
    const u64 players = Resolve(NA::kPlayerTable);
    if (lists == 0 || players == 0 || team < 0 || team > 1) {
        return -1;
    }
    for (u32 k = 0; k < NA::kTeamListLen; ++k) {
        s32 p = -1, role = 0, ctrl = 0;
        if (!Read(lists + u64(team) * NA::kTeamListStride + 4ull * k, &p, sizeof p) || p < 0 ||
            p >= s32(NA::kPlayerCount)) {
            break;
        }
        const u64 pl = players + u64(p) * NA::kPlayerStride;
        if (Read(pl + NA::kPlayerRole, &role, sizeof role) && Read(pl + NA::kPlayerCtrl, &ctrl, sizeof ctrl) &&
            role != 3 && ctrl == 1) {
            return p;
        }
    }
    return -1;
}

// `exit`: the fight-left line. The controllers may already be gone, so it is logged at INFO and never replaces the
// last in-fight verdict (OwnershipOk, the match-end line).
void LogSolo(State& s, int local_player, const std::vector<NO::Controller>& ctrls, const char* when,
             bool exit = false) {
    NO::SoloFacts f;
    f.local_player = local_player;
    f.reader = local_player; // TwoPadSink: pad read k returns session player k's input
    f.me_setting = Profile::SoloScreenPlayer(); // ME when set, else the role (host 0, joiner 1)
    f.fighter = TeamHuman(f.reader);
    bool ports_read = !ctrls.empty();
    f.port_fighter = -1;
    for (const auto& c : ctrls) {
        if (f.fighter >= 0 && c.player == f.fighter) {
            f.fighter_source = c.source;
            f.fighter_port = c.port;
        }
        ports_read = ports_read && c.port >= 0;
        if (c.source == NA::kSourcePad && c.port == f.reader) {
            f.port_fighter = f.port_fighter == -1 ? c.player : f.port_fighter; // the first, in root order
        }
    }
    if (!ports_read) {
        f.port_fighter = -2;
    }
    if (const auto tv = ReadAt<s32>(NA::kTwoViews)) {
        f.two_views = *tv;
    }
    f.view0 = ReadAt<s32>(NA::kViewWord0).value_or(-1);
    f.me = ReadAt<s32>(NA::kMe).value_or(-1);
    const NO::OwnVerdict v = NO::CheckSolo(f);
    if (exit) {
        LOG_INFO(Lib_Pad, "jstars native: {} {} (exit line; the verdict stays {})", when, v.line,
                 NO::ToString(s.solo_own));
        return;
    }
    s.solo_own = v.own;
    if (v.own == NO::Own::Ok) {
        LOG_INFO(Lib_Pad, "jstars native: {} {}", when, v.line);
    } else {
        LOG_ERROR(Lib_Pad, "jstars native: {} {}", when, v.line);
    }
}

// The per-PC ranges follow guest memory every first-run boundary (G is resolved the same on both PCs at the same
// frame: the chain's pointers are shared state). A change bumps the generation (resim re-configures its regions).
void UpdateSoloRanges(State& s, u64 frame) {
    const auto want = NO::SoloRanges(Resolve(NA::kTwoViews), Resolve(NA::kViewWordA), Resolve(NA::kViewWords));
    auto set = std::make_shared<NL::RangeSet>();
    for (const auto& r : want) {
        set->Add({r.name, r.addr, r.size, NL::Mode::SaveLocal});
    }
    std::string err;
    if (!set->Finalize(&err)) {
        if (s.range_logs < 20) {
            ++s.range_logs;
            LOG_ERROR(Lib_Pad, "jstars native: frame {}: per-PC ranges refused: {}", frame, err);
        }
        return;
    }
    const std::string text = set->Describe();
    if (text == s.range_text) {
        return;
    }
    s.range_text = text;
    SetRanges(s, std::move(set));
    if (s.range_logs < 20) {
        ++s.range_logs;
        LOG_INFO(Lib_Pad, "jstars native: frame {}: per-PC ranges (not hashed, restored as this PC's own): {}", frame,
                 text.empty() ? std::string("none") : text);
    }
}

// Ownership lines: the fight start, then 60 / 300 / 900 / 1800 / 3600 frames in, and the fight end.
constexpr u64 kSoloChecks[] = {60, 300, 900, 1800, 3600};

void SoloBoundary(State& s, u64 frame, int local_player) {
    const auto ctrls = NO::FindControllers(Mem(), s.eboot);
    UpdateSoloRanges(s, frame);
    const bool in = s.fight.UpdateFight(ctrls.size() >= 2, SceneKey(s.eboot));
    if (in && !s.solo_in) {
        s.solo_in = true;
        s.solo_entered = frame;
        s.solo_lines = 0;
        LOG_INFO(Lib_Pad, "jstars native: fight at frame {} (single view): controllers {}", frame,
                 ControllerText(ctrls));
        LogSolo(s, local_player, ctrls, "fight start:");
    } else if (!in && s.solo_in) {
        LogSolo(s, local_player, ctrls, "fight left:", true);
        s.solo_in = false;
    } else if (in && s.solo_lines < int(std::size(kSoloChecks)) &&
               frame - s.solo_entered >= kSoloChecks[size_t(s.solo_lines)]) {
        ++s.solo_lines;
        LogSolo(s, local_player, ctrls, "in fight:");
    }
}

// ---- the Online Battle takeover (PARKED) ---------------------------------------------------------------------------

void TakeoverBoundary(State& s, u64 frame, int local_player, int num_players) {
    const u32 kind = ReadAt<u32>(NA::kBattleKind).value_or(0);
    const bool in = s.scene.Update(kind, SceneKey(s.eboot));
    if (in && !s.in_battle) {
        Enter(s, frame, local_player, num_players);
    } else if (!in && s.in_battle) {
        Leave(s, "battle left:");
    } else if (in && s.arm_pending) {
        TryArm(s, frame);
    } else if (in && s.own_lines < 4 && frame - s.entered_frame >= u64(900) * u64(s.own_lines + 1)) {
        ++s.own_lines;
        LogOwnership(s, "in battle:");
    }
    if (!s.slots) {
        // native mode outside an online battle: pad 1 serves this PC's own input (no records)
        s.slots = std::make_unique<NO::SlotBufferSink>(NO::SlotBufferConfig{}, Mem(), local_player, num_players,
                                                      NO::SlotMap{});
        s.own.local_player = local_player;
    }
}

} // namespace

void OnBoundary(u64 frame, int local_player, int num_players) {
    if (!On()) {
        return;
    }
    auto& s = Get();
    if (s.eboot == 0 && !ModuleBase("eboot", s.eboot)) {
        return;
    }
    BeginReads();
    if (TakeoverOn()) {
        TakeoverBoundary(s, frame, local_player, num_players);
    } else {
        SoloBoundary(s, frame, local_player);
    }
}

void OnFrame(Netcore::Frame frame, const Netcore::InputFrame& in) {
    if (!On()) {
        return;
    }
    auto& s = Get();
    // records only while this PC owns the pad take (before that the game's own take fills them)
    if (s.slots && s.armed_ok) {
        s.slots->OnFrame(frame, in);
    }
}

bool PadRead(int read_player, const Netcore::InputFrame& in, Netcore::Input8* out) {
    if (!On()) {
        return Get().two.PadRead(read_player, in, out);
    }
    auto& s = Get();
    if (!s.slots) {
        return s.two.PadRead(read_player, in, out); // before the first boundary of the link
    }
    return s.slots->PadRead(read_player, in, out);
}

bool SaveLocal(s32 frame) {
    auto& s = Get();
    if (s.ranges->Bytes(NL::Mode::SaveLocal) == 0) {
        return true;
    }
    return s.store.Save(frame, *s.ranges, [](uint64_t a, void* d, size_t n) { return Read(a, d, n); });
}

bool CanRestoreLocal(s32 frame) {
    auto& s = Get();
    return s.ranges->Bytes(NL::Mode::SaveLocal) == 0 || s.store.Has(frame);
}

bool RestoreLocal(s32 frame) {
    auto& s = Get();
    if (s.ranges->Bytes(NL::Mode::SaveLocal) == 0) {
        return true;
    }
    s.store.DropAfter(frame);
    return s.store.Restore(frame, *s.ranges, [](uint64_t a, const void* src, size_t n) { return Write(a, src, n); });
}

void DiscardLocalBefore(s32 frame) {
    Get().store.DiscardBefore(frame);
}

Netcore::Input8 SenderInput(const Netcore::Input8& in) {
    if (!On()) {
        return in;
    }
    const auto& s = Get();
    return s.armed_ok ? NO::SenderInput(in, s.camera) : in;
}

u64 LocalGeneration() {
    return Get().generation;
}

void OnEnd() {
    if (!On()) {
        return;
    }
    auto& s = Get();
    if (s.solo_in) {
        LOG_INFO(Lib_Pad, "jstars native: match end: the last ownership check was {}", NO::ToString(s.solo_own));
        s.solo_in = false;
    }
    s.range_text.clear();
    Leave(s, "match end:");
    SetRanges(s, nullptr);
}

bool OwnershipOk() {
    return Get().solo_own == NO::Own::Ok;
}

} // namespace JStars::Net::NativeGlue
