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
    // body empty = GET, else POST with Content-Type application/json. proof non-empty: sent as the header
    // "x-jstars-proof: <proof>" (API v1.3: lobby signalling GETs); "" = no such header.
    virtual HttpResponse Request(const std::string& url, const std::string& body, int timeout_ms,
                                 const std::string& proof) = 0;
};
// WinHTTP on Windows (HTTPS, system proxy settings, TLS by the OS); null elsewhere.
std::unique_ptr<HttpClient> MakeSystemHttpClient();

struct TurnCreds {
    std::string username, credential;
    std::vector<NetAddress> servers; // resolved UDP TURN servers, best first
    int ttl_s = 0;                   // how long they last (API v1.3: 1200); 0 = not given
};

class TurnClient;

// The signalling id of a session (API doc): hex of the first 16 bytes of HMAC-SHA1("jstars-session-v1", nonce BE).
std::string SessionId(uint64_t nonce);
// JSON helpers (exact API shapes). Candidates with a kind the API has no word for are skipped.
std::string CandidatesJson(const std::vector<Candidate>& cands);     // {"cands":[...]}
bool ParsePeerJson(const std::string& body, bool* has_peer, std::vector<Candidate>* cands);
bool ParseTurnJson(const std::string& body, std::string* username, std::string* credential,
                   std::vector<std::string>* udp_urls); // "turn:host:port?transport=udp" only
// "host:port" / "[v6]:port" / "turn:host:port?transport=udp" -> host, port (default_port when missing).
bool SplitHostPort(const std::string& text, std::string* host, uint16_t* port, uint16_t default_port);
// launcher.json signal_url, strictly: "https://host[:port][/path]" (scheme case-insensitive). Refuses userinfo, query,
// fragment, whitespace, hosts outside [A-Za-z0-9.-] or a bracketed IPv6 literal, empty labels and a trailing dot. Plain
// http only when the host is exactly 127.0.0.1, localhost or [::1]. host is lower-case without brackets; port defaults
// to 443 / 80; path is "" or "/a/b" (no trailing slash).
bool ParseSignalUrl(const std::string& url, std::string* host, uint16_t* port, bool* https, std::string* path);
// getaddrinfo, IPv4 and IPv6 (IPv4 first). Blocking.
std::vector<NetAddress> Resolve(const std::string& host, uint16_t port);

class SignalPort {
public:
    virtual ~SignalPort() = default;
    // Replace this PC's published list (sent as soon as possible; later calls replace earlier ones).
    virtual void Publish(const std::vector<Candidate>& cands) = 0;
    // The other PC's newest list since the last call (true when there is a new one).
    virtual bool TakePeer(std::vector<Candidate>* cands) = 0;
    // Ask once for relay credentials; TakeTurn: 0 = still waiting, 1 = *out filled, -1 = not available. Lobby sessions
    // only (API v1.3: a join-code session gets none, -1 at once without asking).
    virtual void RequestTurn() = 0;
    virtual int TakeTurn(TurnCreds* out) = 0;
    // Ask again for fresh relay credentials (a relay path in use: they last 20 minutes). Allowed after Linked (the Worker
    // renews for the session's 4 hours); not after Bye or closed_today. TakeTurn then answers 0 until the new answer.
    virtual void RenewTurn() {}
    // The STUN servers (resolved); 0 = still resolving, 1 = filled, -1 = none.
    virtual int TakeStun(std::vector<NetAddress>* out) = 0;
    // Plain words for the support line ("ok", "no answer", "not set", "bad address", "closed today", ...).
    virtual std::string State() const = 0;
    // True while a wait the server asked for (429 / 503 busy retry_after_s) is still running: the ladder does not end
    // a match for "busy" before the client has asked again.
    virtual bool ServerWaiting() const { return false; }

    // Best effort POST .../bye (1.5 s timeout), then no more requests. Non-blocking; the destructor waits (at most about
    // 2 s) for it to go out. Safe when the URL is not set, and after Linked (then ignored).
    virtual void Bye() = 0;
    // POST .../linked once (the Worker then expires the session), then no more polling or posting for good.
    virtual void Linked() = 0;

    // The other PC as of the newest answer: {peer: {bye, cands, age_s}, linked}. age_s counts on locally between
    // answers (so it grows while the Worker does not answer); -1 = unknown. The ladder gives up on bye or age_s > 45.
    struct PeerInfo {
        bool known = false;
        bool bye = false;
        bool linked = false;
        int age_s = -1;
    };
    virtual PeerInfo Peer() const = 0;
};

struct WorkerSignalConfig {
    std::string base_url;      // launcher.json signal_url, e.g. "https://jstars-meet.example.workers.dev"
    std::string stun_server = "stun.cloudflare.com:3478";
    uint64_t nonce = 0;
    bool joiner = false;
    std::string token;         // the lobby room member token ("" for join-code games and the linked relaunch)
    std::string key;           // the lobby role key (API v1.3, JSTARS_NETPLAY_KEY), 32 hex
    bool lobby = false;        // a lobby session. Proof (API v1.3): list POSTs, /v1/turn and the GET header
                               // x-jstars-proof carry the token, else the key, never the nonce; bye and linked carry the
                               // token, else the key, else the session nonce (the Worker checks SessionId(nonce) == sid).
                               // Join-code sessions carry no proof and get no relay.
};
// Runs a thread: resolves the STUN server, POSTs on Publish and again every 10 s as a heartbeat, polls GET on the API
// cadence (1 s for the first minute, 3 s to 10 min, then 10 s), POST /v1/turn on RequestTurn and resolves the TURN host;
// all Worker requests stop after Linked, Bye or a 503 closed_today. An invalid base_url behaves as not set ("bad
// address"). `http` is owned.
std::unique_ptr<SignalPort> MakeWorkerSignal(const WorkerSignalConfig& cfg, std::unique_ptr<HttpClient> http);

// Keeps a linked relay path's credentials fresh (API v1.3: they last ttl_s, 20 minutes, renewed per role at most 2 at
// once, then 1 per 10 minutes): about 2 minutes before they end it asks the Worker again (SignalPort::RenewTurn) and
// hands the answer to the TURN client (TurnClient::SetCredentials). A failed ask is tried again a minute later, 5 times
// in a row at most. Single-threaded (the relay proxy's thread).
class RelayRenewer {
public:
    // got_us: when the current credentials came; ttl_s 0 = 1200.
    RelayRenewer(SignalPort* sig, int64_t got_us, int ttl_s);
    void Tick(int64_t now_us, TurnClient* turn);
    int64_t NextUs() const { return next_us_; }   // when the next ask goes out (INT64_MAX: never again)
    int Renewed() const { return renewed_; }
    int Failed() const { return failed_; }
    static int64_t DelayUs(int ttl_s);            // ttl - 120 s (at least half the ttl)

private:
    SignalPort* sig_;
    int64_t next_us_;
    bool asking_ = false;
    int renewed_ = 0, failed_ = 0, failed_in_row_ = 0;
};

} // namespace JStars::Net::Traversal
