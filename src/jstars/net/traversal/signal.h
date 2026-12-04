// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// signal.h -- the connection ladder's side of the meeting Worker (research/LOBBY_ROOMS_API.md, "Signalling" and
// "Relay credentials"): publish this PC's candidates, read the other PC's, fetch TURN credentials, resolve the STUN
// server. HTTPS through the system's WinHTTP on Windows (no new library); elsewhere MakeSystemHttpClient returns null
// and the ladder skips these steps.
//
// SignalPort is what the ladder (ladder.h) sees: non-blocking calls; the real one (MakeWorkerSignal) does the HTTP and
// DNS work on its own thread. Tests use an in-memory fake. Nothing logs addresses.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "jstars/net/address.h"
#include "jstars/net/traversal/wire.h"

namespace JStars::Net::Traversal {

struct HttpResponse {
    int status = 0;      // 0 = no answer (error says why, plain words)
    std::string body;
    std::string error;
};

class HttpClient {
public:
    virtual ~HttpClient() = default;
    // body empty = GET, else POST with Content-Type application/json.
    virtual HttpResponse Request(const std::string& url, const std::string& body, int timeout_ms) = 0;
};
// WinHTTP on Windows (HTTPS, system proxy settings, TLS by the OS); null elsewhere.
std::unique_ptr<HttpClient> MakeSystemHttpClient();

struct TurnCreds {
    std::string username, credential;
    std::vector<NetAddress> servers; // resolved UDP TURN servers, best first
};

// The signalling id of a session (API doc): hex of the first 16 bytes of HMAC-SHA1("jstars-session-v1", nonce BE).
std::string SessionId(uint64_t nonce);
// JSON helpers (exact API shapes). Candidates with a kind the API has no word for are skipped.
std::string CandidatesJson(const std::vector<Candidate>& cands);     // {"cands":[...]}
bool ParsePeerJson(const std::string& body, bool* has_peer, std::vector<Candidate>* cands);
bool ParseTurnJson(const std::string& body, std::string* username, std::string* credential,
                   std::vector<std::string>* udp_urls); // "turn:host:port?transport=udp" only
// "host:port" / "[v6]:port" / "turn:host:port?transport=udp" -> host, port (default_port when missing).
bool SplitHostPort(const std::string& text, std::string* host, uint16_t* port, uint16_t default_port);
// getaddrinfo, IPv4 and IPv6 (IPv4 first). Blocking.
std::vector<NetAddress> Resolve(const std::string& host, uint16_t port);

class SignalPort {
public:
    virtual ~SignalPort() = default;
    // Replace this PC's published list (sent as soon as possible; later calls replace earlier ones).
    virtual void Publish(const std::vector<Candidate>& cands) = 0;
    // The other PC's newest list since the last call (true when there is a new one).
    virtual bool TakePeer(std::vector<Candidate>* cands) = 0;
    // Ask once for relay credentials; TakeTurn: 0 = still waiting, 1 = *out filled, -1 = not available.
    virtual void RequestTurn() = 0;
    virtual int TakeTurn(TurnCreds* out) = 0;
    // The STUN servers (resolved); 0 = still resolving, 1 = filled, -1 = none.
    virtual int TakeStun(std::vector<NetAddress>* out) = 0;
    // Plain words for the support line ("ok", "no answer", "not set", ...).
    virtual std::string State() const = 0;
};

struct WorkerSignalConfig {
    std::string base_url;      // launcher.json signal_url, e.g. "https://jstars-meet.example.workers.dev"
    std::string stun_server = "stun.cloudflare.com:3478";
    uint64_t nonce = 0;
    bool joiner = false;
};
// Runs a thread: resolves the STUN server, POSTs on Publish, polls GET on the API cadence (1 s for the first minute,
// 3 s to 10 min, then 10 s), POST /v1/turn on RequestTurn and resolves the TURN host. `http` is owned.
std::unique_ptr<SignalPort> MakeWorkerSignal(const WorkerSignalConfig& cfg, std::unique_ptr<HttpClient> http);

} // namespace JStars::Net::Traversal
