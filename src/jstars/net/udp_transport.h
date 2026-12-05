// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// udp_transport.h -- netcore's Transport over one real non-blocking UDP socket (Winsock on Windows, BSD sockets elsewhere).
//
// Offline safety (same rule as the fork's game P2P socket): unless online was explicitly switched on, the socket binds
// 127.0.0.1 (or ::1), so nothing outside this PC can reach it and no firewall prompt appears.
//
// Addresses are small slots: slot 0 = host (peer0), slot 1 = joiner (peer1). The joiner fills slot 0 from the join code.
// The host does not know the joiner's address in advance: a datagram from an unknown sender is handed up with
// from = kUnknownBase + k, and the netplay layer adopts it into slot 1 (Adopt) only after a handshake packet with the right
// session nonce. Sends to an unknown index reach that sender (used for one short "wrong session" reply).
//
// Nothing here logs. Addresses are never printed anywhere; logs say "peer0" / "peer1" (SlotName).
#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>
#include <span>
#include <string>

#include "address.h"
#include "jstars/netcore/transport.h"

namespace JStars::Net {

inline constexpr uint16_t kDefaultPort = 31415;

// Implemented by transports that can bind an unknown sender to a peer slot after it proved itself.
class AddressAdopter {
public:
    virtual ~AddressAdopter() = default;
    virtual bool Adopt(int from, int address) = 0;
};

struct UdpConfig {
    uint16_t port = kDefaultPort; // 0 = any free port
    bool online = false;          // false: bind loopback only (the default until the player clicks Host/Join)
    bool ipv6 = false;            // IPv6 socket (dual-stack when online)
    bool allow_fallback = true;   // port busy (second instance on this PC): try the next 16 ports
    bool has_bind = false;        // online + IPv4 socket: bind this one address instead of every adapter
    NetAddress bind;
};

struct UdpStats {
    uint64_t sent = 0, received = 0, bytes_sent = 0, bytes_received = 0;
    uint64_t send_errors = 0, dropped_oversize = 0, dropped_no_slot = 0, unknown_senders = 0;
    uint64_t largest_sent = 0;  // bytes of the largest datagram handed to Send
    uint64_t over_vpn_size = 0; // datagrams above kVpnSafeDatagram (sent anyway; would fragment inside a VPN tunnel)
};

// Every netplay datagram stays at or below this (netcore kMaxPacket, state sync kSyncPacketCap): WireGuard tunnels
// (Tailscale) carry 1280-byte IP packets, so anything larger is fragmented on the VPN route.
inline constexpr size_t kVpnSafeDatagram = 1200;

class UdpTransport final : public Netcore::Transport, public AddressAdopter {
public:
    static constexpr int kSlots = 8;
    static constexpr int kUnknownBase = 1000;
    static constexpr int kUnknownRing = 8;
    static constexpr size_t kMaxDatagram = 1500;

    UdpTransport() = default;
    ~UdpTransport() override;
    UdpTransport(const UdpTransport&) = delete;
    UdpTransport& operator=(const UdpTransport&) = delete;

    // Opens and binds. On failure returns false and a plain-language reason in *error.
    bool Open(const UdpConfig& cfg, std::string* error = nullptr);
    void Close();
    bool IsOpen() const { return open_; }
    uint16_t BoundPort() const { return port_; }
    bool BoundToLoopback() const { return loopback_; }

    void SetPeer(int address, const NetAddress& addr);
    void ClearPeer(int address);
    bool PeerBound(int address) const;
    bool Adopt(int from, int address) override;
    const UdpStats& Stats() const { return stats_; }

    // "peer0", "peer1", ... ("unknown" for an unbound sender). The only way a PC is ever named in a log.
    static const char* SlotName(int address);

    // Netcore::Transport
    void Send(int to, std::span<const uint8_t> data) override;
    int Receive(int& from, uint8_t* buf, size_t cap) override;
    // Steady-clock microseconds at which the datagram the last Receive returned arrived: stamped by the receive
    // thread when it runs (else the time Receive read it from the socket; TEST lag: the time it was released).
    int64_t LastArrivalUs() const override { return last_arrival_us_; }

    // Receive thread: blocks on the socket, reads every datagram the moment it arrives, stamps it and queues it;
    // Receive pops the queue and WaitReadable wakes on the queue. Nothing else changes for the caller (addresses are
    // still resolved in Receive, on the caller's thread). Start after Open; Close stops it.
    bool StartReceiveThread();
    bool ReceiveThreadRunning() const { return rx_thread_.joinable(); }

    // Blocks until a datagram is waiting in the socket or `timeout_us` passed, whichever is first. Wakes within
    // microseconds of the arrival (Windows: the socket signals an event, the timeout is a high-resolution waitable
    // timer, so neither depends on the 15.6 ms system timer; elsewhere poll()). Spurious early returns are allowed;
    // the caller just receives as usual. Does not read the socket, so it may run without the lock the receiving code
    // holds. Returns true if data was signalled, false on timeout or when the socket is closed.
    // One waiting thread at a time.
    bool WaitReadable(int64_t timeout_us);
    // Test impairment only: microseconds until the oldest held datagram is due (0 = due now), or -1 if none is held.
    // Callers cap their WaitReadable timeout with it (held datagrams do not signal the socket). Same lock as Receive.
    int64_t HeldDueInUs() const;

    // Test-only impairment (netplay test switches JSTARS_NETPLAY_TEST_LAG_MS / _LOSS_PCT; off by default): every
    // received datagram is held `lag_us` before Receive hands it up (both copies set it: lag each way), and every
    // sent datagram is dropped with probability `loss_pct` / 100 (deterministic per seed).
    void SetTestImpairment(int64_t lag_us, double loss_pct, uint64_t seed);
    // Test-only jitter on top of the lag (JSTARS_NETPLAY_TEST_JITTER_MS): each received datagram is held a further
    // 0..jitter_us (uniform, deterministic per seed); arrival order is kept.
    void SetTestJitter(int64_t jitter_us, uint64_t seed);
    struct ImpairStats {
        uint64_t held = 0, dropped = 0;
    };
    const ImpairStats& Impairment() const { return impair_stats_; }

private:
    int ReceiveRaw(int& from, uint8_t* buf, size_t cap);
    struct Held {
        int64_t due;
        int from;
        std::vector<uint8_t> bytes;
    };
    int64_t lag_us_ = 0;
    int64_t jitter_us_ = 0;
    uint64_t jitter_rng_ = 0;
    int64_t last_due_ = 0;
    uint32_t loss_ppm_ = 0;
    uint64_t rng_ = 0;
    std::deque<Held> held_;
    std::array<uint8_t, kMaxDatagram> rx_held_{};
    ImpairStats impair_stats_;

    struct Slot {
        bool bound = false;
        NetAddress addr;
    };
    bool SendTo(const NetAddress& a, const uint8_t* p, size_t n);

    uint64_t sock_ = ~uint64_t(0);
    void* read_event_ = nullptr; // Windows: WSAEVENT signalled on FD_READ (WaitReadable)
    int64_t last_arrival_us_ = -1;
    // receive thread
    struct Queued {
        int64_t at;
        std::array<uint8_t, 128> addr; // sockaddr_storage
        std::vector<uint8_t> bytes;
    };
    void ReceiveThreadMain();
    void StopReceiveThread();
    std::thread rx_thread_;
    std::atomic<bool> rx_stop_{false};
    std::mutex q_mutex_;
    std::condition_variable q_cv_;  // non-Windows
    std::deque<Queued> q_;
    void* q_event_ = nullptr;        // Windows: auto-reset event set on every queued datagram
    uint64_t q_dropped_ = 0;         // queue full (consumer stalled): oldest dropped
    bool open_ = false;
    bool v6_ = false;
    bool loopback_ = true;
    bool wsa_ = false;
    uint16_t port_ = 0;
    std::array<Slot, kSlots> slots_{};
    std::array<Slot, kUnknownRing> unknown_{};
    int unknown_next_ = 0;
    UdpStats stats_;
    std::array<uint8_t, 2048> rx_{}; // larger than kMaxDatagram: an oversize datagram is seen whole (or as 2048) and dropped
};

} // namespace JStars::Net
