// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// handshake.h -- what two PCs compare before a delay-based netplay match may start, and the plain-language reason when a
// pairing is refused. Runs on the netplay socket before the netcore session starts (packets start with 'J','H'; netcore's
// start with 'J','N'). The comparison is symmetric, so both players see the same reason.
//
// Compared: netplay layer version, netcore protocol version, roles (one host, one joiner), session nonce (from the join
// code), fork build id, game version, eboot SHA-256 (the hash only), config digest, CPU math digest + MXCSR, input delay.
//
// CPU math digest: the game uses approximate reciprocal instructions (rcpps / rsqrtps) whose results differ between CPU
// vendors. The fork patches GUEST code to compute them with AMD tables; host code is not patched. So the digest must run
// through the same AMD-table path the guest uses: the glue injects that function (RecipFn). The default
// (IntrinsicRecip, plain SSE) is for host tests only: its value (cpu_math_digest_intrinsics) is this CPU's raw result and
// differs between AMD and Intel by design. With JSTARS_CPU_MATH_DET=1 (tester profile) every PC's guest path gives the
// canonical AMD bits and the handshake value is the AMD one, f5b560fa9aeaea51 at MXCSR 0x1F80 (cpu_math_test.cpp).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

namespace JStars::Net {

inline constexpr uint8_t kNetVersion = 1;    // this layer's packet format
inline constexpr uint16_t kNetMagic = 0x484A; // bytes 'J','H'
inline constexpr size_t kMaxBuildLabel = 31;
// The readable config text: up to kMaxConfigText bytes. The Hello's first config field holds at most kLegacyConfigText
// (whole words); the rest goes in a tagged, length-prefixed extension (kConfigExtTag, u16 length) that Hellos of earlier
// builds of this release ignore. With a 31-byte label the Hello stays under kVpnSafeDatagram (1200).
inline constexpr size_t kMaxConfigText = 1024;
inline constexpr size_t kLegacyConfigText = 255;
inline constexpr uint8_t kConfigExtTag = 0xC7;

enum class Role : uint8_t { Host = 0, Join = 1 };

// The eboot hash a PC sends when it could not compute its own (module not found, file unreadable): all zero, which no
// real SHA-256 is. A PC sending it is not refused on the game file check; the check is skipped for the pair (logged).
inline constexpr std::array<uint8_t, 32> kEbootUnknown{};
inline bool EbootKnown(const std::array<uint8_t, 32>& h) {
    return h != kEbootUnknown;
}

struct HandshakeInfo {
    Role role = Role::Host;
    uint8_t core_protocol = 0;          // Netcore::kProtocolVersion
    uint64_t build_id = 0;              // fork build word
    std::string build_label;            // shown in the refusal text, e.g. "tb1-1a2b3c4" (<= 31 printable ASCII)
    uint32_t game_version = 0;          // 102 = v1.02
    std::array<uint8_t, 32> eboot_sha256{}; // kEbootUnknown when this PC could not hash its eboot
    uint64_t config_digest = 0;         // settings that change the simulation
    // The same settings as "key=value" words separated by spaces (netplay_profile.h ConfigText), so a refusal can name
    // the one that differs. Optional trailing fields of the Hello (<= kMaxConfigText printable ASCII); "" = not sent.
    std::string config_text;
    // Decoded from a Hello that cut its text at kLegacyConfigText with no extension (an earlier build): its last word
    // and the keys after it are unknown, so a refusal never names them.
    bool config_text_partial = false;
    uint64_t determinism_digest = 0;    // DeterminismDigest(...)
    uint32_t mxcsr = 0;                 // ReadMxcsr() on the gameplay thread
    uint8_t input_delay = 2;            // starting input delay, frames
    uint64_t session_nonce = 0;         // from the join code
};

enum class Refusal : uint8_t {
    None,
    NetVersion,  // netplay layer version differs
    CoreVersion, // netcore protocol differs
    BothHost,
    BothJoin,
    Session,     // the join code is for another (older) session
    Build,
    GameVersion,
    Eboot,
    Config,
    CpuMath,     // determinism digest or MXCSR differ
    Delay,
    Timeout,     // nobody answered
};

struct Verdict {
    Refusal reason = Refusal::None;
    std::string message; // empty when accepted
    bool Ok() const { return reason == Refusal::None; }
};

// Symmetric comparison: Compare(a, b).reason == Compare(b, a).reason.
Verdict Compare(const HandshakeInfo& local, const HandshakeInfo& remote);
// The text for a refusal (local/remote fill in builds, delays, versions).
std::string RefusalText(Refusal r, const HandshakeInfo& local, const HandshakeInfo& remote);
// Text for refusals known without the other side's details (Timeout, Session, NetVersion with only their version byte).
std::string RefusalText(Refusal r, uint8_t their_net_version = 0);
// The first setting that differs between two config texts, in player words ("" when none can be named): the mode, the
// session save or the build by name; any other (internal) switch as "a different build".
std::string ConfigDifferenceText(const std::string& local_text, const std::string& remote_text,
                                 bool local_partial = false, bool remote_partial = false);
// The same difference for logs: "prediction window (window) differs (theirs 4, yours 8)".
std::string ConfigDifferenceDetail(const std::string& local_text, const std::string& remote_text,
                                   bool local_partial = false, bool remote_partial = false);

// ---- CPU math digest ----
// in: 4 floats; out: the reciprocal and reciprocal-square-root approximations of each, exactly as the game computes them.
using RecipFn = void (*)(const float in[4], float rcp_out[4], float rsqrt_out[4]);
void IntrinsicRecip(const float in[4], float rcp_out[4], float rsqrt_out[4]); // plain rcpps / rsqrtps (tests)
inline constexpr int kDigestVectors = 65536;
// Hash of rcp/rsqrt over a fixed set of kDigestVectors vectors (normals across the exponent range, denormals, zeros,
// infinities, powers of two and their neighbours) together with the MXCSR control bits in force.
uint64_t DeterminismDigest(RecipFn fn = IntrinsicRecip);
// The value the handshake sends (HandshakeInfo::determinism_digest): DeterminismDigest(fn), run on the gameplay thread
// (its MXCSR seeds the hash), with the number of guest patch sites left native folded in when this PC patches at all.
// Nothing else goes in: how many sites were patched, trapped or found by the sweep differs between a native-path PC
// (AMD, nothing patched) and a patching PC (Intel, 393 sites) and does not change any result.
uint64_t CpuMathHandshakeValue(RecipFn fn, bool patching_path, uint64_t sites_left_native);
// MXCSR of the calling thread with the sticky exception flags (bits 0-5) cleared.
uint32_t ReadMxcsr();

// ---- packets ----
enum class NetPacket : uint8_t { Hello = 1, WrongSession = 2, End = 3 };

// End of a running match, sent by the PC that ends it (desync, quit).
enum class EndCode : uint8_t { Desync = 1, Quit = 2, Internal = 3 };

struct NetHeader {
    uint8_t version = kNetVersion;
    NetPacket type = NetPacket::Hello;
    uint64_t nonce = 0;
};

bool IsNetPacket(const uint8_t* p, size_t n);
// Header of a netplay-layer packet (any version: magic, version, type and nonce never move).
bool DecodeNetHeader(std::span<const uint8_t> data, NetHeader& out);

size_t EncodeHello(const HandshakeInfo& info, bool have_yours, uint8_t* buf, size_t cap);
bool DecodeHello(std::span<const uint8_t> data, HandshakeInfo& out, bool& have_yours);
// Reply to a sender that used the wrong nonce: echoes their nonce so they know the reply is about them.
size_t EncodeWrongSession(uint64_t their_nonce, uint8_t* buf, size_t cap);
size_t EncodeEnd(uint64_t nonce, EndCode code, int32_t frame, uint8_t* buf, size_t cap);
bool DecodeEnd(std::span<const uint8_t> data, EndCode& code, int32_t& frame);

// ---- state machine (pure: the caller does the sending and the clock) ----
class Handshake {
public:
    enum class State : uint8_t { Pending, Agreed, Refused, TimedOut };

    // timeout_ms <= 0: wait forever (a host waiting for its joiner).
    Handshake(const HandshakeInfo& local, int timeout_ms);
    void Start(int64_t now_us);
    // A decoded Hello from the other PC.
    void OnHello(const HandshakeInfo& remote, bool remote_has_mine, int64_t now_us);
    // Their Hello had another netplay version (only the header could be read).
    void OnVersionMismatch(uint8_t their_version);
    void OnWrongSession();
    void Poll(int64_t now_us);
    // True when a Hello should go out now (resend cadence 100 ms; at once after the first Hello from them).
    bool WantSend(int64_t now_us);
    size_t BuildHello(uint8_t* buf, size_t cap) const;

    State GetState() const { return state_; }
    const Verdict& GetVerdict() const { return verdict_; }
    bool HaveRemote() const { return have_remote_; }
    const HandshakeInfo& Remote() const { return remote_; }
    const HandshakeInfo& Local() const { return local_; }

private:
    void Refuse(Refusal r, std::string msg);
    HandshakeInfo local_;
    HandshakeInfo remote_;
    int timeout_ms_;
    State state_ = State::Pending;
    Verdict verdict_;
    bool have_remote_ = false;
    bool remote_has_mine_ = false;
    bool send_now_ = true;
    int64_t start_us_ = -1;
    int64_t last_send_us_ = INT64_MIN / 2;
};

} // namespace JStars::Net
