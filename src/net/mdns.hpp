// SPDX-License-Identifier: Apache-2.0
// DNS-SD advertisement of `_fidenne-core._tcp` (PROTOCOL.md §8.1, discovery.1).
//
// Two layers:
//  * a small, portable mDNS message codec and answer logic (pure functions,
//    unit tested and fuzzed), and
//  * Advertiser: on Linux/BSD our own responder on UDP 5353 that shares the
//    port with Avahi or another responder (SO_REUSEADDR + SO_REUSEPORT);
//    on macOS dns_sd (src/platform/mdns_mac.cpp) and on Windows
//    DnsServiceRegister (src/platform/mdns_win.cpp).
//
// Privacy: TXT carries exactly v, id, st, ht. The host name is derived from the
// core id, never from the machine or user name. Only interfaces that carry a
// bound listener address are joined and answered on.
#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace fidenne::mdns {

constexpr uint16_t kPort = 5353;
constexpr const char* kServiceType = "_fidenne-core._tcp";
constexpr const char* kDefaultInstance = "FIDENNE Core";
constexpr uint32_t kHostTtl = 120;     // SRV, A, AAAA (RFC 6762 §10)
constexpr uint32_t kOtherTtl = 4500;   // PTR, TXT

enum Type : uint16_t { A = 1, PTR = 12, TXT = 16, AAAA = 28, SRV = 33, ANY = 255 };

// ---- codec ----

struct Question {
    std::string name;   // dotted, no trailing dot, case kept
    uint16_t type = 0;
    bool unicast = false;   // QU bit
};

struct Record {
    std::string name;
    uint16_t type = 0;
    uint16_t cls = 1;
    bool flush = false;   // cache-flush bit
    uint32_t ttl = 0;
    std::string rdata;    // canonical rdata: names inside PTR/SRV are expanded (uncompressed wire form)
    std::string target;   // PTR/SRV target name (dotted), empty otherwise
    uint16_t port = 0;    // SRV only
};

struct Message {
    uint16_t id = 0, flags = 0;
    std::vector<Question> qd;
    std::vector<Record> an, ns, ar;
    bool response() const { return flags & 0x8000; }
};

// Strict parser. Returns false on any malformed input (truncation, compression
// loop or forward pointer, label > 63, name > 255, counts beyond the data).
bool parse(const uint8_t* data, size_t size, Message& out);

// Case-insensitive (ASCII) DNS name comparison.
bool name_equal(const std::string& a, const std::string& b);

// ---- service description ----

struct IfaceAddrs {
    std::vector<std::array<uint8_t, 4>> v4;
    std::vector<std::array<uint8_t, 16>> v6;
    bool empty() const { return v4.empty() && v6.empty(); }
};

struct ServiceInfo {
    std::string instance = kDefaultInstance;   // one DNS label, UTF-8
    std::string host;                           // one label, e.g. "fidenne-0123456789abcdef"
    uint16_t port = 19420;
    std::string id16;                           // TXT id
    std::string st = "unclaimed";               // TXT st: unclaimed | ready
    std::string ht = "headless";                // TXT ht: headless | app

    std::string service_name() const;    // "_fidenne-core._tcp.local"
    std::string instance_name() const;   // "<instance>._fidenne-core._tcp.local"
    std::string host_name() const;       // "<host>.local"
};

// core_name format (PROTOCOL.md §5.2/§8.1): NFC UTF-8, 1..63 bytes, no Cc/Cf/Zl/Zp.
bool valid_instance(const std::string& s);
// "Name" -> "Name (2)", "Name (2)" -> "Name (3)". The name is never cut
// (PROTOCOL.md §8.1): when "<name> (n)" would exceed 63 bytes the default
// name is used instead ("FIDENNE Core (n)").
std::string next_instance(const std::string& s);
// Fills id16/host from a core id (first 16 lowercase hex). False if not hex.
bool set_identity(ServiceInfo& svc, const std::string& core_id);
// TXT rdata: exactly v=1, id, st, ht in that order.
std::string txt_rdata(const ServiceInfo& svc);
// Parses TXT rdata into key=value strings (for tests and the probe tool).
std::vector<std::string> txt_strings(const std::string& rdata);

// ---- packets ----

// Unsolicited announcement (ttl_scale 1) or goodbye (ttl_scale 0): PTR, SRV,
// TXT and the interface addresses.
std::vector<uint8_t> announcement(const ServiceInfo& svc, const IfaceAddrs& ifa, bool goodbye);
// Probe query: QU ANY for the instance and host names with our SRV, TXT and
// addresses in the authority section (RFC 6762 §8.1).
std::vector<uint8_t> probe(const ServiceInfo& svc, const IfaceAddrs& ifa);

enum class ReplyMode { None, Multicast, Unicast };
struct Reply {
    ReplyMode mode = ReplyMode::None;
    std::vector<uint8_t> packet;
};

// Answer to one received packet. `legacy` = source port is not 5353 (RFC 6762
// §6.7: unicast reply, same id, question echoed, TTL capped at 10, no flush).
Reply answer(const ServiceInfo& svc, const IfaceAddrs& ifa, const Message& query, bool legacy);

// True when `m` (a response) holds a record for our instance name with SRV
// data that differs from ours: another host uses the name (RFC 6762 §9).
bool conflicts(const ServiceInfo& svc, const Message& m);
// Simultaneous probe tie-break (RFC 6762 §8.2): true when `m` is a probe for
// our instance name whose authority SRV is lexicographically later than ours,
// i.e. we lose and must wait one second before probing again.
bool loses_tiebreak(const ServiceInfo& svc, const Message& m);

// ---- interface selection and source checks (pure; unit tested) ----

// One address of one local interface (from getifaddrs / GetAdaptersAddresses).
struct IfEntry {
    std::string name;
    unsigned index = 0;
    bool up = false, multicast = false;
    std::string ip;   // as sockaddr_ip() prints it (same form as Server::bound_ips())
    int prefix = 0;   // netmask length
};
struct Net {
    bool v6 = false;
    std::array<uint8_t, 16> addr{};   // v4 uses the first 4 bytes
    int prefix = 0;
};
struct Link {
    std::string name;
    IfaceAddrs addrs;        // advertised A / AAAA (bound LAN addresses only)
    std::vector<Net> nets;   // their subnets, for the on-link check
};

// Interface names that never carry mDNS (PLAN §6.1): container bridges and
// veths, VM bridges, VPN / overlay tunnels.
bool excluded_ifname(const std::string& name);
// Links to advertise on: addresses that have a listener (`bound`), are LAN
// class (classify_ip, as pairing uses), sit on an up multicast interface and
// whose interface name is not excluded. Keyed by interface index.
std::map<unsigned, Link> select_links(const std::vector<IfEntry>& entries, const std::vector<std::string>& bound);
// RFC 6762 §11 / PLAN §6.1: a legacy (unicast-reply) query is answered only
// when its source is on the link: inside a subnet of the receiving interface
// (IPv4), or link-local / inside a bound prefix (IPv6).
bool on_link(const Link& l, const uint8_t* addr, bool v6);

// Per-source reply budget (token bucket). At most `max_sources` are tracked;
// when full, the stalest entry is dropped.
class SourceLimiter {
public:
    explicit SourceLimiter(double per_sec = 5, double burst = 10, size_t max_sources = 256)
        : rate_(per_sec), burst_(burst), max_(max_sources) {}
    bool allow(const std::string& source, int64_t now_ms);
    size_t tracked() const { return buckets_.size(); }
private:
    struct Bucket { double tokens; int64_t last_ms; };
    double rate_, burst_;
    size_t max_;
    std::map<std::string, Bucket> buckets_;
};

// ---- advertiser ----

struct Options {
    bool enabled = true;                       // headless default on (PLAN Q2)
    std::string instance = kDefaultInstance;
    uint16_t port = 19420;
    std::string core_id;                       // first 16 hex used
    std::string host_type = "headless";
    // Addresses that currently have a listener. Only LAN-class ones on
    // eligible interfaces (select_links) are joined and answered on; an empty
    // list withdraws everywhere.
    std::function<std::vector<std::string>()> bound_ips;
    // True once the Core is claimed (Core::claimed(), PROTOCOL.md §5.1): TXT st=ready.
    std::function<bool()> claimed;
    int refresh_sec = 5;
};

class Advertiser {
public:
    explicit Advertiser(Options opts);
    ~Advertiser();
    Advertiser(const Advertiser&) = delete;
    Advertiser& operator=(const Advertiser&) = delete;
    // Starts the responder thread (or the platform registration). False if
    // disabled or the socket could not be opened; the Core keeps running.
    bool start();
    // Sends goodbyes (TTL 0) on every joined interface and stops. Idempotent.
    void stop();
    // Current instance name (may carry a " (n)" suffix after a conflict).
    std::string instance() const;
    struct Impl;
private:
    std::unique_ptr<Impl> impl_;
};

} // namespace fidenne::mdns
