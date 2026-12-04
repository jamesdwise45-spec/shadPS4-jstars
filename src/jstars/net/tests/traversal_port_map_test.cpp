// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// traversal_port_map_test.cpp -- PCP, NAT-PMP and UPnP-IGD against fake routers on 127.0.0.1: mapping, fallback order,
// refresh, unmap, fault 725 / 718 handling, chunked replies, budget, anti-spoof SSDP, CGNAT detection. No traffic leaves
// 127.0.0.1: every request names its fake endpoints.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "jstars/net/traversal/port_map.h"
#include "jstars/netcore/tests/check.h"

using namespace JStars::Net;
using namespace JStars::Net::Traversal;

namespace {

#ifdef _WIN32
using Sock = SOCKET;
const Sock kBad = INVALID_SOCKET;
using SockLen = int;
void CloseSock(Sock s) { closesocket(s); }
#else
using Sock = int;
const Sock kBad = -1;
using SockLen = socklen_t;
void CloseSock(Sock s) { ::close(s); }
#endif

bool Readable(Sock s, int ms) {
#ifdef _WIN32
    fd_set rs;
    FD_ZERO(&rs);
    FD_SET(s, &rs);
    timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = ms * 1000;
    return select(0, &rs, nullptr, nullptr, &tv) > 0;
#else
    pollfd p{};
    p.fd = s;
    p.events = POLLIN;
    return poll(&p, 1, ms) > 0;
#endif
}

sockaddr_in Lo(uint16_t port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(0x7F000001);
    return a;
}

Sock Bound(int type, uint16_t& port) {
    Sock s = socket(AF_INET, type, type == SOCK_DGRAM ? IPPROTO_UDP : IPPROTO_TCP);
    if (s == kBad)
        return kBad;
    sockaddr_in a = Lo(0);
    if (bind(s, reinterpret_cast<sockaddr*>(&a), SockLen(sizeof(a))) != 0) {
        CloseSock(s);
        return kBad;
    }
    SockLen len = SockLen(sizeof(a));
    getsockname(s, reinterpret_cast<sockaddr*>(&a), &len);
    port = ntohs(a.sin_port);
    if (type == SOCK_STREAM)
        listen(s, 8);
    return s;
}

uint16_t G16(const uint8_t* p) { return uint16_t((p[0] << 8) | p[1]); }
uint32_t G32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}
void P16(uint8_t* p, uint16_t v) {
    p[0] = uint8_t(v >> 8);
    p[1] = uint8_t(v);
}
void P32(uint8_t* p, uint32_t v) {
    p[0] = uint8_t(v >> 24);
    p[1] = uint8_t(v >> 16);
    p[2] = uint8_t(v >> 8);
    p[3] = uint8_t(v);
}

double MsSince(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}

bool HasDigit(const std::string& s) {
    for (char c : s)
        if (c >= '0' && c <= '9')
            return true;
    return false;
}

// ---------------------------------------------------------------------------------------------------------------------
// PCP / NAT-PMP fake on one UDP port

class FakePmp {
public:
    enum Mode { Pcp, PmpOnly, Silent };
    struct Pkt {
        int version = -1, op = -1;
        uint32_t lifetime = 0;
        std::array<uint8_t, 12> nonce{};
        std::array<uint8_t, 16> client{};
        int proto = 0;
        uint16_t iport = 0, eport = 0;
    };
    explicit FakePmp(Mode m) : mode_(m) {
        s_ = Bound(SOCK_DGRAM, port_);
        th_ = std::thread([this] { Run(); });
    }
    ~FakePmp() {
        stop_ = true;
        th_.join();
        CloseSock(s_);
    }
    uint16_t Port() const { return port_; }
    std::vector<Pkt> Log() {
        std::lock_guard lk(mu_);
        return log_;
    }

private:
    void Run() {
        uint8_t b[1500];
        while (!stop_) {
            if (!Readable(s_, 20))
                continue;
            sockaddr_in from{};
            SockLen fl = SockLen(sizeof(from));
            const auto n = recvfrom(s_, reinterpret_cast<char*>(b), int(sizeof(b)), 0,
                                    reinterpret_cast<sockaddr*>(&from), &fl);
            if (n <= 0)
                continue;
            Handle(b, size_t(n), from);
        }
    }
    void Reply(const uint8_t* r, size_t n, const sockaddr_in& to) {
        sendto(s_, reinterpret_cast<const char*>(r), int(n), 0, reinterpret_cast<const sockaddr*>(&to),
               SockLen(sizeof(to)));
    }
    void Handle(const uint8_t* b, size_t n, const sockaddr_in& from) {
        Pkt p;
        if (n >= 2) {
            p.version = b[0];
            p.op = b[1];
        }
        if (b[0] == 2 && n >= 60) {
            p.lifetime = G32(b + 4);
            std::memcpy(p.client.data(), b + 8, 16);
            std::memcpy(p.nonce.data(), b + 24, 12);
            p.proto = b[36];
            p.iport = G16(b + 40);
            p.eport = G16(b + 42);
        } else if (b[0] == 0 && b[1] == 1 && n >= 12) {
            p.iport = G16(b + 4);
            p.eport = G16(b + 6);
            p.lifetime = G32(b + 8);
        }
        {
            std::lock_guard lk(mu_);
            log_.push_back(p);
        }
        if (mode_ == Silent)
            return;
        if (b[0] == 2) {
            if (mode_ == PmpOnly) { // RFC 6886: unsupported version, answered in NAT-PMP format
                uint8_t r[8] = {0, uint8_t(0x80 | (b[1] & 0x7F)), 0, 1};
                P32(r + 4, 1234);
                Reply(r, sizeof(r), from);
                return;
            }
            if (n < 60 || b[1] != 1)
                return;
            uint8_t r[60] = {};
            r[0] = 2;
            r[1] = 0x81;
            r[3] = 0;
            P32(r + 4, p.lifetime == 0 ? 0 : std::min<uint32_t>(p.lifetime, 3600));
            P32(r + 8, 777);
            std::memcpy(r + 24, b + 24, 12);
            r[36] = b[36];
            P16(r + 40, p.iport);
            P16(r + 42, p.eport ? p.eport : p.iport);
            r[54] = 0xFF;
            r[55] = 0xFF;
            r[56] = 203;
            r[57] = 0;
            r[58] = 113;
            r[59] = 7;
            Reply(r, sizeof(r), from);
            return;
        }
        if (b[0] != 0 || mode_ != PmpOnly)
            return;
        if (b[1] == 0) {
            uint8_t r[12] = {0, 128, 0, 0};
            P32(r + 4, 1234);
            r[8] = 198;
            r[9] = 51;
            r[10] = 100;
            r[11] = 23;
            Reply(r, sizeof(r), from);
        } else if (b[1] == 1 && n >= 12) {
            uint8_t r[16] = {0, 129, 0, 0};
            P32(r + 4, 1234);
            P16(r + 8, p.iport);
            const bool del = p.lifetime == 0;
            P16(r + 10, del ? 0 : (p.eport ? p.eport : p.iport));
            P32(r + 12, del ? 0 : std::min<uint32_t>(p.lifetime, 3600));
            Reply(r, sizeof(r), from);
        }
    }

    Mode mode_;
    Sock s_ = kBad;
    uint16_t port_ = 0;
    std::atomic<bool> stop_{false};
    std::thread th_;
    std::mutex mu_;
    std::vector<Pkt> log_;
};

// ---------------------------------------------------------------------------------------------------------------------
// UPnP IGD fake: SSDP responder (unicast) + HTTP server for the description and SOAP control

struct UpnpOpts {
    bool variant_b = false;   // /igd/desc.xml, URLBase, WANPPPConnection, prefixed/odd-case tags, read-until-close
    bool chunked = false;     // SOAP replies in chunked encoding
    bool fault725 = false;    // first AddPortMapping with a lease fails with 725
    int conflicts = 0;        // first N AddPortMapping fail with 718
    bool spoof = false;       // the SSDP reply names another host (127.0.0.2) than the one answering
    bool spoof_then_legit = false;
};

class FakeUpnp {
public:
    struct Call {
        std::string action;
        std::map<std::string, std::string> args;
    };
    explicit FakeUpnp(UpnpOpts o) : o_(o) {
        udp_ = Bound(SOCK_DGRAM, ssdp_port_);
        tcp_ = Bound(SOCK_STREAM, http_port_);
        th_ = std::thread([this] { Run(); });
    }
    ~FakeUpnp() {
        stop_ = true;
        th_.join();
        CloseSock(udp_);
        CloseSock(tcp_);
    }
    uint16_t SsdpPort() const { return ssdp_port_; }
    uint16_t HttpPort() const { return http_port_; }
    int HttpRequests() const { return http_requests_; }
    int SsdpQueries() const { return ssdp_queries_; }
    std::vector<Call> Calls() {
        std::lock_guard lk(mu_);
        return calls_;
    }
    std::vector<std::string> Sts() {
        std::lock_guard lk(mu_);
        return sts_;
    }

private:
    void Run() {
        while (!stop_) {
            if (Readable(udp_, 5))
                Ssdp();
            if (Readable(tcp_, 5)) {
                Sock c = accept(tcp_, nullptr, nullptr);
                if (c != kBad) {
                    Serve(c);
                    CloseSock(c);
                }
            }
        }
    }
    void Ssdp() {
        char b[2048];
        sockaddr_in from{};
        SockLen fl = SockLen(sizeof(from));
        const auto n = recvfrom(udp_, b, int(sizeof(b) - 1), 0, reinterpret_cast<sockaddr*>(&from), &fl);
        if (n <= 0)
            return;
        const std::string m(b, size_t(n));
        if (m.rfind("M-SEARCH * HTTP/1.1", 0) != 0 || m.find("ssdp:discover") == std::string::npos)
            return;
        ++ssdp_queries_;
        const size_t st = m.find("\r\nST: ");
        const std::string stv = st == std::string::npos ? "" : m.substr(st + 6, m.find("\r\n", st + 6) - st - 6);
        {
            std::lock_guard lk(mu_);
            sts_.push_back(stv);
        }
        if (stv != "urn:schemas-upnp-org:device:InternetGatewayDevice:1")
            return;
        const std::string path = o_.variant_b ? "/igd/desc.xml" : "/rootDesc.xml";
        const auto reply = [&](const char* host) {
            const std::string r = "HTTP/1.1 200 OK\r\nCACHE-CONTROL: max-age=120\r\nST: " + stv +
                                  "\r\nUSN: uuid:fake-igd::" + stv + "\r\nEXT:\r\nSERVER: Fake/1.0 UPnP/1.1 Fake/1.0\r\n"
                                  "Location: http://" + host + ":" + std::to_string(http_port_) + path + "\r\n\r\n";
            sendto(udp_, r.data(), int(r.size()), 0, reinterpret_cast<const sockaddr*>(&from), SockLen(sizeof(from)));
        };
        if (o_.spoof || o_.spoof_then_legit)
            reply("127.0.0.2");
        if (!o_.spoof)
            reply("127.0.0.1");
    }
    static std::string Between(const std::string& s, const std::string& a, const std::string& b, bool& found) {
        const size_t i = s.find(a);
        found = false;
        if (i == std::string::npos)
            return {};
        const size_t j = s.find(b, i + a.size());
        if (j == std::string::npos)
            return {};
        found = true;
        return s.substr(i + a.size(), j - i - a.size());
    }
    void Send(Sock c, const std::string& s) {
        size_t off = 0;
        while (off < s.size()) {
            const auto n = send(c, s.data() + off, int(s.size() - off), 0);
            if (n <= 0)
                return;
            off += size_t(n);
        }
    }
    void Respond(Sock c, int status, const std::string& body, bool chunked, bool no_length) {
        std::string h = "HTTP/1.1 " + std::to_string(status) + (status == 200 ? " OK" : " Internal Server Error") +
                        "\r\nContent-Type: text/xml; charset=\"utf-8\"\r\nServer: Fake/1.0\r\nConnection: close\r\n";
        if (chunked) {
            h += "Transfer-Encoding: chunked\r\n\r\n";
            for (size_t i = 0; i < body.size(); i += 37) {
                const std::string part = body.substr(i, 37);
                char line[32];
                std::snprintf(line, sizeof(line), "%zx;ext=1\r\n", part.size());
                h += line + part + "\r\n";
            }
            h += "0\r\n\r\n";
        } else if (no_length) {
            h += "\r\n" + body;
        } else {
            h += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
        }
        Send(c, h);
#ifdef _WIN32
        shutdown(c, SD_SEND);
#else
        shutdown(c, SHUT_WR);
#endif
        char drain[256];
        for (int i = 0; i < 20 && Readable(c, 10); ++i)
            if (recv(c, drain, int(sizeof(drain)), 0) <= 0)
                break;
    }
    std::string Desc() const {
        const std::string base = "http://127.0.0.1:" + std::to_string(http_port_);
        if (!o_.variant_b)
            return "<?xml version=\"1.0\"?>\r\n<root xmlns=\"urn:schemas-upnp-org:device-1-0\">"
                   "<specVersion><major>1</major><minor>0</minor></specVersion>\n<device>"
                   "<deviceType>urn:schemas-upnp-org:device:InternetGatewayDevice:1</deviceType>"
                   "<friendlyName>Fake Router</friendlyName><UDN>uuid:fake-igd</UDN>\n"
                   "<serviceList><service><serviceType>urn:schemas-upnp-org:service:Layer3Forwarding:1</serviceType>"
                   "<serviceId>urn:upnp-org:serviceId:L3Forwarding1</serviceId><SCPDURL>/L3F.xml</SCPDURL>"
                   "<controlURL>/ctl/L3F</controlURL><eventSubURL>/evt/L3F</eventSubURL></service></serviceList>\n"
                   "<deviceList><device><deviceType>urn:schemas-upnp-org:device:WANDevice:1</deviceType>"
                   "<serviceList><service><serviceType>urn:schemas-upnp-org:service:WANCommonInterfaceConfig:1"
                   "</serviceType><serviceId>urn:upnp-org:serviceId:WANCommonIFC1</serviceId>"
                   "<SCPDURL>/WANCfg.xml</SCPDURL><controlURL>/ctl/CmnIfCfg</controlURL>"
                   "<eventSubURL>/evt/CmnIfCfg</eventSubURL></service></serviceList>\n"
                   "<deviceList><device><deviceType>urn:schemas-upnp-org:device:WANConnectionDevice:1</deviceType>"
                   "<serviceList><service><serviceType>urn:schemas-upnp-org:service:WANIPConnection:1</serviceType>"
                   "<serviceId>urn:upnp-org:serviceId:WANIPConn1</serviceId><SCPDURL>/WANIPCn.xml</SCPDURL>"
                   "<controlURL>ctl/IPConn</controlURL><eventSubURL>/evt/IPConn</eventSubURL></service>"
                   "</serviceList></device></deviceList></device></deviceList>\n"
                   "<presentationURL>http://127.0.0.1/</presentationURL></device></root>\r\n";
        return "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<!-- <service><serviceType>urn:schemas-upnp-org:service:"
               "WANIPConnection:1</serviceType><controlURL>/decoy</controlURL></service> -->\n"
               "<ns0:root xmlns:ns0=\"urn:schemas-upnp-org:device-1-0\">\n  <ns0:URLBase>" + base +
               "/base/</ns0:URLBase>\n  <ns0:device>\n    <ns0:deviceType>urn:schemas-upnp-org:device:"
               "InternetGatewayDevice:1</ns0:deviceType>\n    <ns0:deviceList>\n      <ns0:device>\n"
               "        <ns0:deviceList>\n          <ns0:device>\n            <ns0:serviceList>\n"
               "              <ns0:service>\n                <ns0:serviceType>\n                  "
               "urn:schemas-upnp-org:service:WANPPPConnection:1 \n                </ns0:serviceType>\n"
               "                <ns0:serviceId>urn:upnp-org:serviceId:WANPPPConn1</ns0:serviceId>\n"
               "                <ns0:CONTROLURL>ctl/ppp</ns0:CONTROLURL>\n                <ns0:eventSubURL/>\n"
               "              </ns0:service>\n            </ns0:serviceList>\n          </ns0:device>\n"
               "        </ns0:deviceList>\n      </ns0:device>\n    </ns0:deviceList>\n  </ns0:device>\n"
               "</ns0:root>\n";
    }
    static std::string Envelope(const std::string& inner) {
        return "<?xml version=\"1.0\"?>\r\n<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
               "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body>" +
               inner + "</s:Body></s:Envelope>\r\n";
    }
    static std::string Fault(int code) {
        return Envelope("<s:Fault><faultcode>s:Client</faultcode><faultstring>UPnPError</faultstring><detail>"
                        "<UPnPError xmlns=\"urn:schemas-upnp-org:control-1-0\"><errorCode>" +
                        std::to_string(code) + "</errorCode><errorDescription>x</errorDescription></UPnPError>"
                        "</detail></s:Fault>");
    }
    void Serve(Sock c) {
        std::string req;
        char b[4096];
        size_t he = std::string::npos;
        size_t want = 0;
        for (int i = 0; i < 200; ++i) {
            if (!Readable(c, 10))
                continue;
            const auto n = recv(c, b, int(sizeof(b)), 0);
            if (n <= 0)
                break;
            req.append(b, size_t(n));
            if (he == std::string::npos) {
                he = req.find("\r\n\r\n");
                if (he != std::string::npos) {
                    const size_t cl = req.find("Content-Length: ");
                    want = cl == std::string::npos ? 0 : size_t(std::atoi(req.c_str() + cl + 16));
                }
            }
            if (he != std::string::npos && req.size() >= he + 4 + want)
                break;
        }
        ++http_requests_;
        if (he == std::string::npos)
            return;
        const std::string line = req.substr(0, req.find("\r\n"));
        const std::string body = req.substr(he + 4);
        const std::string desc_path = o_.variant_b ? "/igd/desc.xml" : "/rootDesc.xml";
        const std::string ctl_path = o_.variant_b ? "/base/ctl/ppp" : "/ctl/IPConn";
        const std::string svc = o_.variant_b ? "urn:schemas-upnp-org:service:WANPPPConnection:1"
                                             : "urn:schemas-upnp-org:service:WANIPConnection:1";
        if (line == "GET " + desc_path + " HTTP/1.1") {
            Respond(c, 200, Desc(), false, o_.variant_b);
            return;
        }
        if (line != "POST " + ctl_path + " HTTP/1.1") {
            Respond(c, 404, "", false, false);
            return;
        }
        bool f = false;
        const std::string action = Between(req, "SOAPAction: \"" + svc + "#", "\"", f);
        Call call;
        call.action = f ? action : "?";
        for (const char* k : {"NewRemoteHost", "NewExternalPort", "NewProtocol", "NewInternalPort",
                              "NewInternalClient", "NewEnabled", "NewPortMappingDescription", "NewLeaseDuration"}) {
            bool got = false;
            const std::string v = Between(body, std::string("<") + k + ">", std::string("</") + k + ">", got);
            if (got)
                call.args[k] = v;
        }
        int fault = 0;
        if (call.action == "AddPortMapping") {
            if (o_.fault725 && !did725_ && call.args["NewLeaseDuration"] != "0") {
                did725_ = true;
                fault = 725;
            } else if (conflicts_done_ < o_.conflicts) {
                ++conflicts_done_;
                fault = 718;
            }
        }
        {
            std::lock_guard lk(mu_);
            calls_.push_back(call);
        }
        if (fault) {
            Respond(c, 500, Fault(fault), o_.chunked, false);
            return;
        }
        std::string inner;
        if (call.action == "GetExternalIPAddress")
            inner = "<u:GetExternalIPAddressResponse xmlns:u=\"" + svc +
                    "\"><NewExternalIPAddress>203.0.113.9</NewExternalIPAddress></u:GetExternalIPAddressResponse>";
        else
            inner = "<u:" + call.action + "Response xmlns:u=\"" + svc + "\"/>";
        Respond(c, 200, Envelope(inner), o_.chunked, false);
    }

    UpnpOpts o_;
    Sock udp_ = kBad, tcp_ = kBad;
    uint16_t ssdp_port_ = 0, http_port_ = 0;
    std::atomic<bool> stop_{false};
    std::atomic<int> http_requests_{0}, ssdp_queries_{0};
    bool did725_ = false;
    int conflicts_done_ = 0;
    std::thread th_;
    std::mutex mu_;
    std::vector<Call> calls_;
    std::vector<std::string> sts_;
};

// Every endpoint on 127.0.0.1; `sink` is a silent UDP port so SSDP never goes to the real multicast group.
MapRequest Base(uint16_t pmp_port, uint16_t ssdp_port) {
    MapRequest r;
    r.internal_port = 31415;
    r.gateway = NetAddress::Loopback4(0);
    r.local = NetAddress::Loopback4(0);
    r.pmp_port = pmp_port;
    r.ssdp_target = NetAddress::Loopback4(ssdp_port);
    r.budget_ms = 3000;
    return r;
}

const FakeUpnp::Call* Last(const std::vector<FakeUpnp::Call>& calls, const std::string& action) {
    for (size_t i = calls.size(); i-- > 0;)
        if (calls[i].action == action)
            return &calls[i];
    return nullptr;
}

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);
#ifdef _WIN32
    WSADATA wd;
    if (WSAStartup(MAKEWORD(2, 2), &wd) != 0) {
        std::printf("WSAStartup failed\n");
        return 2;
    }
#endif
    FakePmp sink(FakePmp::Silent); // a UDP port that never answers

    { // names, CGNAT / private detection
        CHECK(std::string(MapMethodName(MapMethod::None)) == "none", "none");
        CHECK(std::string(MapMethodName(MapMethod::Pcp)) == "pcp", "pcp");
        CHECK(std::string(MapMethodName(MapMethod::NatPmp)) == "nat-pmp", "nat-pmp");
        CHECK(std::string(MapMethodName(MapMethod::Upnp)) == "upnp", "upnp");
        CHECK(IsNotInternetV4(NetAddress::V4(100, 64, 0, 1, 0)), "100.64.0.1");
        CHECK(IsNotInternetV4(NetAddress::V4(100, 127, 255, 254, 0)), "100.127.255.254");
        CHECK(!IsNotInternetV4(NetAddress::V4(100, 128, 0, 1, 0)), "100.128.0.1");
        CHECK(!IsNotInternetV4(NetAddress::V4(100, 63, 255, 255, 0)), "100.63.255.255");
        CHECK(IsNotInternetV4(NetAddress::V4(10, 1, 2, 3, 0)), "10.x");
        CHECK(IsNotInternetV4(NetAddress::V4(192, 168, 1, 1, 0)), "192.168.x");
        CHECK(IsNotInternetV4(NetAddress::V4(172, 16, 0, 1, 0)) && IsNotInternetV4(NetAddress::V4(172, 31, 9, 9, 0)),
              "172.16/12");
        CHECK(!IsNotInternetV4(NetAddress::V4(172, 32, 0, 1, 0)), "172.32");
        CHECK(IsNotInternetV4(NetAddress::V4(169, 254, 3, 4, 0)), "169.254");
        CHECK(IsNotInternetV4(NetAddress::V4(127, 0, 0, 1, 0)), "127");
        CHECK(IsNotInternetV4(NetAddress::V4(0, 0, 0, 0, 0)), "0/8");
        CHECK(!IsNotInternetV4(NetAddress::V4(203, 0, 113, 5, 0)), "203.0.113.5");
        CHECK(!IsNotInternetV4(NetAddress::V4(8, 8, 8, 8, 0)), "8.8.8.8");
        NetAddress mapped;
        mapped.v6 = true;
        mapped.ip[10] = mapped.ip[11] = 0xFF;
        mapped.ip[12] = 100;
        mapped.ip[13] = 100;
        CHECK(IsNotInternetV4(mapped), "v4-mapped 100.100");
    }

    { // PCP: map, refresh, unmap
        FakePmp pcp(FakePmp::Pcp);
        MapRequest req = Base(pcp.Port(), sink.Port());
        req.external_port = 40001;
        const MapResult r = MapUdpPort(req);
        CHECK(r.ok && r.method == MapMethod::Pcp, "pcp map ok=%d method=%s detail=%s", r.ok, MapMethodName(r.method),
              r.detail.c_str());
        CHECK(r.external == NetAddress::V4(203, 0, 113, 7, 40001), "pcp external address/port");
        CHECK(r.lease_s == 3600, "pcp granted lease %u", r.lease_s);
        CHECK(r.detail == "pcp: ok", "pcp detail '%s'", r.detail.c_str());
        const auto log = pcp.Log();
        CHECK(log.size() == 1, "pcp packets %zu", log.size());
        if (!log.empty()) {
            const auto& p = log[0];
            CHECK(p.version == 2 && p.op == 1 && p.proto == 17, "pcp header v%d op%d proto%d", p.version, p.op, p.proto);
            CHECK(p.iport == 31415 && p.eport == 40001 && p.lifetime == 7200, "pcp ports/lifetime");
            CHECK(p.nonce == r.pcp_nonce, "nonce kept in the result");
            const std::array<uint8_t, 16> want = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF, 127, 0, 0, 1};
            CHECK(p.client == want, "client address is ::ffff:127.0.0.1");
        }
        bool nonzero = false;
        for (uint8_t b : r.pcp_nonce)
            nonzero = nonzero || b != 0;
        CHECK(nonzero, "nonce random");
        MapResult r2 = r;
        req.lease_s = 1800;
        CHECK(RefreshUdpPort(req, r2), "pcp refresh");
        CHECK(r2.lease_s == 1800 && r2.external == r.external, "pcp refresh lease %u", r2.lease_s);
        CHECK(UnmapUdpPort(req, r2), "pcp unmap");
        const auto log2 = pcp.Log();
        CHECK(log2.size() == 3, "pcp packets after refresh+unmap %zu", log2.size());
        if (log2.size() == 3) {
            CHECK(log2[1].lifetime == 1800 && log2[1].nonce == r.pcp_nonce && log2[1].eport == 40001, "refresh pkt");
            CHECK(log2[2].lifetime == 0 && log2[2].nonce == r.pcp_nonce && log2[2].iport == 31415, "unmap pkt");
        }
    }

    { // NAT-PMP-only router: PCP answered with version 0 -> fall back
        FakePmp pmp(FakePmp::PmpOnly);
        MapRequest req = Base(pmp.Port(), sink.Port());
        const auto t0 = std::chrono::steady_clock::now();
        MapResult r = MapUdpPort(req);
        const double ms = MsSince(t0);
        CHECK(r.ok && r.method == MapMethod::NatPmp, "pmp map ok=%d detail=%s", r.ok, r.detail.c_str());
        CHECK(r.detail == "pcp: unsupported; nat-pmp: ok", "pmp detail '%s'", r.detail.c_str());
        CHECK(r.external == NetAddress::V4(198, 51, 100, 23, 31415), "pmp external address/port");
        CHECK(r.lease_s == 3600, "pmp lease %u", r.lease_s);
        CHECK(ms < 500, "pmp fallback fast: %.0f ms", ms);
        auto log = pmp.Log();
        CHECK(log.size() == 3 && log[0].version == 2 && log[1].op == 0 && log[2].op == 1, "pcp, op0, op1 order");
        if (log.size() == 3)
            CHECK(log[2].iport == 31415 && log[2].eport == 31415 && log[2].lifetime == 7200, "pmp map packet");
        CHECK(RefreshUdpPort(req, r), "pmp refresh");
        CHECK(UnmapUdpPort(req, r), "pmp unmap");
        log = pmp.Log();
        CHECK(log.size() == 5, "pmp packets %zu", log.size());
        if (log.size() == 5) {
            CHECK(log[3].op == 1 && log[3].eport == 31415 && log[3].lifetime == 7200, "pmp refresh packet");
            CHECK(log[4].op == 1 && log[4].iport == 31415 && log[4].eport == 0 && log[4].lifetime == 0,
                  "pmp unmap packet: lifetime 0");
        }
        RESULT("portmap_pmp_fallback_ms", "%.1f", ms);
    }

    { // UPnP after silent PCP / NAT-PMP: fallback order, args, refresh, unmap
        FakePmp silent(FakePmp::Silent);
        FakeUpnp up(UpnpOpts{});
        MapRequest req = Base(silent.Port(), up.SsdpPort());
        req.budget_ms = 4000;
        const auto t0 = std::chrono::steady_clock::now();
        MapResult r = MapUdpPort(req);
        const double ms = MsSince(t0);
        CHECK(r.ok && r.method == MapMethod::Upnp, "upnp map ok=%d detail=%s", r.ok, r.detail.c_str());
        CHECK(r.detail == "pcp: no answer; nat-pmp: no answer; upnp: ok", "order detail '%s'", r.detail.c_str());
        CHECK(ms <= 4000 + 150, "within budget %.0f ms", ms);
        CHECK(r.external == NetAddress::V4(203, 0, 113, 9, 31415), "upnp external address/port");
        CHECK(r.lease_s == 7200, "upnp lease %u", r.lease_s);
        const std::string ctl = "http://127.0.0.1:" + std::to_string(up.HttpPort()) + "/ctl/IPConn";
        CHECK(r.upnp_control_url == ctl, "relative controlURL resolved: %s", r.upnp_control_url.c_str());
        CHECK(r.upnp_service == "urn:schemas-upnp-org:service:WANIPConnection:1", "service");
        const auto sl = silent.Log();
        CHECK(sl.size() >= 2 && sl[0].version == 2 && sl.back().version == 0, "pcp tried before nat-pmp");
        const auto sts = up.Sts();
        bool ig1 = false, ig2 = false;
        for (const auto& s : sts) {
            ig1 = ig1 || s == "urn:schemas-upnp-org:device:InternetGatewayDevice:1";
            ig2 = ig2 || s == "urn:schemas-upnp-org:device:InternetGatewayDevice:2";
        }
        CHECK(ig1 && ig2, "M-SEARCH for IGD:1 and IGD:2");
        auto calls = up.Calls();
        const auto* add = Last(calls, "AddPortMapping");
        CHECK(Last(calls, "GetExternalIPAddress") != nullptr, "GetExternalIPAddress called");
        CHECK(add != nullptr, "AddPortMapping called");
        if (add) {
            auto a = add->args;
            CHECK(a.count("NewRemoteHost") && a["NewRemoteHost"].empty(), "NewRemoteHost empty");
            CHECK(a["NewExternalPort"] == "31415" && a["NewInternalPort"] == "31415", "ports");
            CHECK(a["NewProtocol"] == "UDP" && a["NewEnabled"] == "1", "protocol/enabled");
            CHECK(a["NewInternalClient"] == "127.0.0.1", "internal client %s", a["NewInternalClient"].c_str());
            CHECK(a["NewPortMappingDescription"] == "J-Stars VS+ online", "description");
            CHECK(a["NewLeaseDuration"] == "7200", "lease");
        }
        req.lease_s = 600;
        CHECK(RefreshUdpPort(req, r), "upnp refresh");
        calls = up.Calls();
        add = Last(calls, "AddPortMapping");
        CHECK(add && add->args.at("NewLeaseDuration") == "600" && add->args.at("NewExternalPort") == "31415",
              "refresh re-adds same port");
        CHECK(r.lease_s == 600, "refresh lease");
        CHECK(UnmapUdpPort(req, r), "upnp unmap");
        calls = up.Calls();
        const auto* del = Last(calls, "DeletePortMapping");
        CHECK(del && del->args.at("NewExternalPort") == "31415" && del->args.at("NewProtocol") == "UDP" &&
                  del->args.at("NewRemoteHost").empty(),
              "DeletePortMapping args");
        RESULT("portmap_upnp_after_silent_ms", "%.1f", ms);
    }

    { // UPnP: router takes only permanent leases (fault 725)
        FakeUpnp up(UpnpOpts{false, false, true, 0, false, false});
        MapRequest req = Base(sink.Port(), up.SsdpPort());
        req.try_pcp = req.try_pmp = false;
        MapResult r = MapUdpPort(req);
        CHECK(r.ok && r.method == MapMethod::Upnp && r.lease_s == 0, "725 -> permanent ok=%d lease=%u detail=%s",
              r.ok, r.lease_s, r.detail.c_str());
        CHECK(r.detail == "upnp: ok", "detail '%s'", r.detail.c_str());
        auto calls = up.Calls();
        int adds = 0;
        for (const auto& c : calls)
            adds += c.action == "AddPortMapping";
        CHECK(adds == 2, "two AddPortMapping %d", adds);
        const auto* add = Last(calls, "AddPortMapping");
        CHECK(add && add->args.at("NewLeaseDuration") == "0", "retry with lease 0");
        CHECK(RefreshUdpPort(req, r) && r.lease_s == 0, "refresh keeps permanent lease");
        calls = up.Calls();
        add = Last(calls, "AddPortMapping");
        CHECK(add && add->args.at("NewLeaseDuration") == "0", "refresh with lease 0");
    }

    { // UPnP variant B: URLBase, namespaced/odd tags, WANPPPConnection, read-until-close desc, chunked SOAP, 718 x2
        FakeUpnp up(UpnpOpts{true, true, false, 2, false, false});
        MapRequest req = Base(sink.Port(), up.SsdpPort());
        req.try_pcp = req.try_pmp = false;
        req.external_port = 50000;
        MapResult r = MapUdpPort(req);
        CHECK(r.ok && r.method == MapMethod::Upnp, "variant B ok=%d detail=%s", r.ok, r.detail.c_str());
        CHECK(r.external == NetAddress::V4(203, 0, 113, 9, 50002), "conflicts -> port 50002 (got %u)",
              r.external.port);
        const std::string ctl = "http://127.0.0.1:" + std::to_string(up.HttpPort()) + "/base/ctl/ppp";
        CHECK(r.upnp_control_url == ctl, "URLBase-relative control: %s", r.upnp_control_url.c_str());
        CHECK(r.upnp_service == "urn:schemas-upnp-org:service:WANPPPConnection:1", "ppp service");
        const auto calls = up.Calls();
        std::vector<std::string> ports;
        for (const auto& c : calls)
            if (c.action == "AddPortMapping")
                ports.push_back(c.args.at("NewExternalPort"));
        CHECK(ports.size() == 3 && ports[0] == "50000" && ports[1] == "50001" && ports[2] == "50002",
              "ports tried in order (%zu)", ports.size());
        CHECK(UnmapUdpPort(req, r), "variant B unmap");
        const auto calls2 = up.Calls();
        const auto* del = Last(calls2, "DeletePortMapping");
        CHECK(del && del->args.at("NewExternalPort") == "50002", "delete the mapped port");
    }

    { // a router that never answers anything: whole call stays within budget
        FakePmp silent(FakePmp::Silent);
        MapRequest req = Base(silent.Port(), sink.Port());
        req.budget_ms = 1200;
        const auto t0 = std::chrono::steady_clock::now();
        const MapResult r = MapUdpPort(req);
        const double ms = MsSince(t0);
        CHECK(!r.ok && r.method == MapMethod::None, "silent router: no mapping");
        CHECK(r.detail == "pcp: no answer; nat-pmp: no answer; upnp: no router", "silent detail '%s'",
              r.detail.c_str());
        CHECK(ms <= 1200 + 150, "budget respected: %.0f ms", ms);
        CHECK(ms >= 500, "budget used for retries: %.0f ms", ms);
        const auto log = silent.Log();
        CHECK(log.size() >= 3, "retransmissions seen %zu", log.size());
        RESULT("portmap_silent_ms", "%.1f", ms);
    }

    { // closed gateway port: ICMP unreachable ends PCP/NAT-PMP early
        uint16_t closed_port = 0;
        Sock tmp = Bound(SOCK_DGRAM, closed_port);
        CloseSock(tmp);
        MapRequest req = Base(closed_port, sink.Port());
        req.try_upnp = false;
        req.budget_ms = 2000;
        const auto t0 = std::chrono::steady_clock::now();
        const MapResult r = MapUdpPort(req);
        const double ms = MsSince(t0);
        CHECK(!r.ok && r.detail == "pcp: no answer; nat-pmp: no answer", "closed detail '%s'", r.detail.c_str());
        CHECK(ms <= 2000 + 150, "closed port within budget %.0f ms", ms);
        RESULT("portmap_closed_port_ms", "%.1f", ms);
    }

    { // spoofed SSDP reply (LOCATION host differs from the sender) is ignored
        FakeUpnp up(UpnpOpts{false, false, false, 0, true, false});
        MapRequest req = Base(sink.Port(), up.SsdpPort());
        req.try_pcp = req.try_pmp = false;
        req.budget_ms = 1500;
        const MapResult r = MapUdpPort(req);
        CHECK(!r.ok, "spoof: no mapping");
        CHECK(r.detail == "upnp: no router", "spoof detail '%s'", r.detail.c_str());
        CHECK(up.SsdpQueries() > 0, "spoof responder was asked");
        CHECK(up.HttpRequests() == 0, "no HTTP to anyone: %d", up.HttpRequests());
    }

    { // spoofed reply followed by the real one: the real one is used
        FakeUpnp up(UpnpOpts{false, false, false, 0, false, true});
        MapRequest req = Base(sink.Port(), up.SsdpPort());
        req.try_pcp = req.try_pmp = false;
        const MapResult r = MapUdpPort(req);
        CHECK(r.ok && r.method == MapMethod::Upnp, "spoof+legit ok detail=%s", r.detail.c_str());
    }

    { // nothing enabled / no gateway
        MapRequest req = Base(sink.Port(), sink.Port());
        req.gateway = NetAddress{};
        req.try_upnp = false;
        const MapResult r = MapUdpPort(req);
        CHECK(!r.ok && r.detail == "pcp: no gateway; nat-pmp: no gateway", "no gateway '%s'", r.detail.c_str());
        MapResult none;
        CHECK(!RefreshUdpPort(req, none) && !UnmapUdpPort(req, none), "refresh/unmap of a failed map say no");
    }

    { // details never contain addresses or numbers
        FakePmp pcp(FakePmp::Pcp);
        const MapResult r = MapUdpPort(Base(pcp.Port(), sink.Port()));
        CHECK(!HasDigit(r.detail), "no digits in detail '%s'", r.detail.c_str());
    }

#ifdef _WIN32
    WSACleanup();
#endif
    return Check::Finish("traversal_port_map_test");
}
