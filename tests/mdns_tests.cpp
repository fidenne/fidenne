// SPDX-License-Identifier: Apache-2.0
// DNS-SD codec and answer logic (C-06, PROTOCOL.md §8.1). No sockets: the
// live responder is checked with tests/mdns/probe.py, avahi-browse and
// python-zeroconf against a running fidenne-cored.
#include "net/mdns.hpp"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace fidenne::mdns;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

namespace {

// Minimal packet builder for queries (independent of the code under test).
struct Pkt {
    std::vector<uint8_t> b;
    void u16(uint16_t v) { b.push_back(uint8_t(v >> 8)); b.push_back(uint8_t(v)); }
    void u32(uint32_t v) { u16(uint16_t(v >> 16)); u16(uint16_t(v)); }
    void name(const std::vector<std::string>& labels) {
        for (auto& l : labels) { b.push_back(uint8_t(l.size())); b.insert(b.end(), l.begin(), l.end()); }
        b.push_back(0);
    }
    void header(uint16_t id, uint16_t flags, uint16_t qd, uint16_t an, uint16_t ns, uint16_t ar) {
        u16(id); u16(flags); u16(qd); u16(an); u16(ns); u16(ar);
    }
    void question(const std::vector<std::string>& n, uint16_t type, bool qu = false) {
        name(n); u16(type); u16(qu ? 0x8001 : 1);
    }
};

const std::vector<std::string> kSvc = {"_fidenne-core", "_tcp", "local"};
const std::string kCoreId = "0123456789ABCDEF0123456789abcdef0123456789abcdef0123456789abcdef";

ServiceInfo make_svc() {
    ServiceInfo s;
    set_identity(s, kCoreId);
    s.port = 19420;
    return s;
}

IfaceAddrs make_ifa() {
    IfaceAddrs a;
    a.v4.push_back({192, 168, 1, 20});
    a.v6.push_back({0xfd, 0x12, 0x34, 0x56, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1});
    return a;
}

bool parse_vec(const std::vector<uint8_t>& v, Message& m) { return parse(v.data(), v.size(), m); }

const Record* find(const std::vector<Record>& rs, uint16_t type) {
    for (auto& r : rs) if (r.type == type) return &r;
    return nullptr;
}

int count(const std::vector<Record>& rs, uint16_t type) {
    int n = 0;
    for (auto& r : rs) n += r.type == type;
    return n;
}

std::vector<uint8_t> ptr_query(bool qu = false) {
    Pkt p;
    p.header(0, 0, 1, 0, 0, 0);
    p.question(kSvc, PTR, qu);
    return p.b;
}

} // namespace

int main() {
    // ---- identity and names ----
    ServiceInfo svc = make_svc();
    CHECK(svc.id16 == "0123456789abcdef");                    // lowercased
    CHECK(svc.host == "fidenne-0123456789abcdef");           // no machine or user name
    CHECK(svc.host_name() == "fidenne-0123456789abcdef.local");
    CHECK(svc.instance == "FIDENNE Core");
    CHECK(svc.instance_name() == "FIDENNE Core._fidenne-core._tcp.local");
    {
        ServiceInfo bad;
        CHECK(!set_identity(bad, "xyz"));
        CHECK(!set_identity(bad, "0123456789abcdeg"));
    }

    // ---- instance validation and renaming ----
    CHECK(valid_instance("FIDENNE Core"));
    CHECK(valid_instance("거실 코어"));
    CHECK(!valid_instance(""));
    CHECK(!valid_instance(std::string(64, 'a')));
    CHECK(valid_instance(std::string(63, 'a')));
    CHECK(!valid_instance("a\x01" "b"));
    CHECK(!valid_instance("a\x7f"));
    CHECK(!valid_instance(std::string("\xc3\x28", 2)));
    // core_name (PROTOCOL.md §5.2): Cc incl. C1, Cf, Zl, Zp and non-NFC rejected.
    CHECK(!valid_instance("a\xc2\x85" "b"));           // U+0085 (C1)
    CHECK(!valid_instance("a\xe2\x80\x8b" "b"));       // U+200B zero width space (Cf)
    CHECK(!valid_instance("a\xe2\x80\xae" "b"));       // U+202E RTL override (Cf)
    CHECK(!valid_instance("a\xe2\x81\xa6" "b"));       // U+2066 (Cf)
    CHECK(!valid_instance("\xef\xbb\xbf" "a"));        // U+FEFF (Cf)
    CHECK(!valid_instance("a\xe2\x80\xa8" "b"));       // U+2028 (Zl)
    CHECK(!valid_instance("a\xe2\x80\xa9" "b"));       // U+2029 (Zp)
    CHECK(!valid_instance("\xe1\x84\x92\xe1\x85\xa1\xe1\x86\xab"));   // NFD 한
    CHECK(valid_instance("\xed\x95\x9c"));             // NFC 한
    CHECK(valid_instance("Caf\xc3\xa9 (NAS)"));
    CHECK(next_instance("FIDENNE Core") == "FIDENNE Core (2)");
    CHECK(next_instance("FIDENNE Core (2)") == "FIDENNE Core (3)");
    CHECK(next_instance("FIDENNE Core (9)") == "FIDENNE Core (10)");
    CHECK(next_instance("Core (x)") == "Core (x) (2)");
    {
        std::string longk;
        for (int i = 0; i < 21; ++i) longk += "가";   // 63 bytes
        std::string n = next_instance(longk);
        CHECK(n.size() <= 63 && valid_instance(n));
        CHECK(n == "FIDENNE Core (2)");   // never cut (§8.1): default name instead
        std::string fits(59, 'a');         // 59 + " (2)" = 63 bytes: kept whole
        CHECK(next_instance(fits) == fits + " (2)");
        CHECK(next_instance(fits + "b") == "FIDENNE Core (2)");
    }

    // ---- TXT: exactly v, id, st, ht in order ----
    {
        auto t = txt_strings(txt_rdata(svc));
        CHECK(t.size() == 4);
        CHECK(t.size() == 4 && t[0] == "v=1" && t[1] == "id=0123456789abcdef" && t[2] == "st=unclaimed" && t[3] == "ht=headless");
        ServiceInfo r = svc;
        r.st = "ready";
        r.ht = "app";
        auto t2 = txt_strings(txt_rdata(r));
        CHECK(t2.size() == 4 && t2[2] == "st=ready" && t2[3] == "ht=app");
    }

    IfaceAddrs ifa = make_ifa();

    // ---- announcement and goodbye ----
    {
        auto pkt = announcement(svc, ifa, false);
        Message m;
        CHECK(parse_vec(pkt, m));
        CHECK(m.response() && m.id == 0 && m.qd.empty());
        CHECK(count(m.an, PTR) == 2 && count(m.an, SRV) == 1 && count(m.an, TXT) == 1 && count(m.an, A) == 1 && count(m.an, AAAA) == 1);
        const Record* srv = find(m.an, SRV);
        CHECK(srv && srv->port == 19420 && name_equal(srv->target, svc.host_name()) && srv->flush && srv->ttl == kHostTtl);
        const Record* txt = find(m.an, TXT);
        CHECK(txt && txt->rdata == txt_rdata(svc) && txt->flush && txt->ttl == kOtherTtl);
        bool ptr_ok = false, enum_ok = false;
        for (auto& r : m.an) {
            if (r.type == PTR && name_equal(r.name, svc.service_name()) && name_equal(r.target, svc.instance_name()) && !r.flush) ptr_ok = true;
            if (r.type == PTR && name_equal(r.name, "_services._dns-sd._udp.local") && name_equal(r.target, svc.service_name())) enum_ok = true;
        }
        CHECK(ptr_ok && enum_ok);
        const Record* a = find(m.an, A);
        CHECK(a && a->rdata == std::string("\xc0\xa8\x01\x14", 4) && name_equal(a->name, svc.host_name()));
        // Compression keeps the packet small.
        CHECK(pkt.size() < 320);

        auto bye = announcement(svc, ifa, true);
        Message g;
        CHECK(parse_vec(bye, g));
        bool all_zero = !g.an.empty();
        for (auto& r : g.an) all_zero &= r.ttl == 0;
        CHECK(all_zero);
    }

    // ---- instance names with dots and UTF-8 survive the round trip ----
    {
        ServiceInfo d = svc;
        d.instance = "거실 Core v1.2";
        Message m;
        CHECK(parse_vec(announcement(d, ifa, false), m));
        bool found = false;
        for (auto& r : m.an)
            if (r.type == PTR && name_equal(r.target, d.instance_name())) found = true;
        CHECK(found);
        CHECK(d.instance_name() == "거실 Core v1\\.2._fidenne-core._tcp.local");
    }

    // ---- probe ----
    {
        Message m;
        CHECK(parse_vec(probe(svc, ifa), m));
        CHECK(!m.response() && m.qd.size() == 2 && m.qd[0].unicast && m.qd[0].type == ANY);
        CHECK(name_equal(m.qd[0].name, svc.instance_name()) && name_equal(m.qd[1].name, svc.host_name()));
        CHECK(count(m.ns, SRV) == 1 && count(m.ns, TXT) == 1 && count(m.ns, A) == 1);
        bool no_flush = true;
        for (auto& r : m.ns) no_flush &= !r.flush;
        CHECK(no_flush);
        CHECK(!loses_tiebreak(svc, m));   // our own probe looped back
    }

    // ---- answers ----
    {
        Message q;
        CHECK(parse_vec(ptr_query(), q));
        Reply r = answer(svc, ifa, q, false);
        CHECK(r.mode == ReplyMode::Multicast);
        Message m;
        CHECK(parse_vec(r.packet, m));
        CHECK(m.response() && m.id == 0 && m.qd.empty());
        CHECK(count(m.an, PTR) == 1 && count(m.an, SRV) == 0);
        CHECK(count(m.ar, SRV) == 1 && count(m.ar, TXT) == 1 && count(m.ar, A) == 1 && count(m.ar, AAAA) == 1);
        // QU queries from port 5353 are answered by multicast as well.
        Message qu;
        CHECK(parse_vec(ptr_query(true), qu));
        CHECK(answer(svc, ifa, qu, false).mode == ReplyMode::Multicast);
    }
    {
        // Case-insensitive match.
        Pkt p;
        p.header(0, 0, 1, 0, 0, 0);
        p.question({"_FIDENNE-CORE", "_TCP", "LOCAL"}, PTR);
        Message q;
        CHECK(parse_vec(p.b, q));
        CHECK(answer(svc, ifa, q, false).mode == ReplyMode::Multicast);
    }
    {
        // Service type enumeration.
        Pkt p;
        p.header(0, 0, 1, 0, 0, 0);
        p.question({"_services", "_dns-sd", "_udp", "local"}, PTR);
        Message q, m;
        CHECK(parse_vec(p.b, q));
        Reply r = answer(svc, ifa, q, false);
        CHECK(r.mode == ReplyMode::Multicast && parse_vec(r.packet, m));
        CHECK(m.an.size() == 1 && m.an[0].type == PTR && name_equal(m.an[0].target, svc.service_name()));
    }
    {
        // Other services and other names: silence.
        Pkt p;
        p.header(0, 0, 2, 0, 0, 0);
        p.question({"_http", "_tcp", "local"}, PTR);
        p.question({"nas", "local"}, A);
        Message q;
        CHECK(parse_vec(p.b, q));
        CHECK(answer(svc, ifa, q, false).mode == ReplyMode::None);
    }
    {
        // A response is never answered; a non-zero opcode is not a query.
        Pkt p;
        p.header(0, 0x8400, 1, 0, 0, 0);
        p.question(kSvc, PTR);
        Message q;
        CHECK(parse_vec(p.b, q));
        CHECK(answer(svc, ifa, q, false).mode == ReplyMode::None);
        Pkt o;
        o.header(0, 0x2000, 1, 0, 0, 0);
        o.question(kSvc, PTR);
        CHECK(parse_vec(o.b, q));
        CHECK(answer(svc, ifa, q, false).mode == ReplyMode::None);
    }
    {
        // SRV / TXT / host queries.
        std::vector<std::string> inst = {"FIDENNE Core", "_fidenne-core", "_tcp", "local"};
        std::vector<std::string> host = {"fidenne-0123456789abcdef", "local"};
        Pkt p;
        p.header(0, 0, 1, 0, 0, 0);
        p.question(inst, SRV);
        Message q, m;
        CHECK(parse_vec(p.b, q));
        Reply r = answer(svc, ifa, q, false);
        CHECK(parse_vec(r.packet, m) && count(m.an, SRV) == 1 && count(m.an, TXT) == 0 && count(m.ar, A) == 1);
        Pkt h;
        h.header(0, 0, 1, 0, 0, 0);
        h.question(host, AAAA);
        CHECK(parse_vec(h.b, q));
        r = answer(svc, ifa, q, false);
        CHECK(parse_vec(r.packet, m) && count(m.an, AAAA) == 1 && count(m.an, A) == 0);
        // An interface without IPv4 has nothing to say for A.
        IfaceAddrs only6;
        only6.v6 = ifa.v6;
        Pkt h4;
        h4.header(0, 0, 1, 0, 0, 0);
        h4.question(host, A);
        CHECK(parse_vec(h4.b, q));
        CHECK(answer(svc, only6, q, false).mode == ReplyMode::None);
    }
    {
        // Known-answer suppression: a fresh PTR in the query suppresses it;
        // one with less than half the TTL left does not.
        for (uint32_t ttl : {4500u, 100u}) {
            Pkt p;
            p.header(0, 0, 1, 1, 0, 0);
            p.question(kSvc, PTR);
            p.name(kSvc);
            p.u16(PTR);
            p.u16(1);
            p.u32(ttl);
            Pkt rd;
            rd.name({"FIDENNE Core", "_fidenne-core", "_tcp", "local"});
            p.u16(uint16_t(rd.b.size()));
            p.b.insert(p.b.end(), rd.b.begin(), rd.b.end());
            Message q;
            CHECK(parse_vec(p.b, q));
            ReplyMode mode = answer(svc, ifa, q, false).mode;
            CHECK(ttl == 4500u ? mode == ReplyMode::None : mode == ReplyMode::Multicast);
        }
    }
    {
        // Legacy unicast (source port != 5353): same id, question echoed,
        // TTL capped at 10, no cache-flush bits.
        Pkt p;
        p.header(0xBEEF, 0x0100, 1, 0, 0, 0);
        p.question(kSvc, PTR);
        Message q, m;
        CHECK(parse_vec(p.b, q));
        Reply r = answer(svc, ifa, q, true);
        CHECK(r.mode == ReplyMode::Unicast && parse_vec(r.packet, m));
        CHECK(m.id == 0xBEEF && m.qd.size() == 1 && name_equal(m.qd[0].name, svc.service_name()));
        bool capped = true;
        for (auto* sec : {&m.an, &m.ar})
            for (auto& rr : *sec) capped &= rr.ttl <= 10 && !rr.flush;
        CHECK(capped && !m.an.empty());
    }

    // ---- conflicts and probe tie-break ----
    {
        auto srv_response = [&](uint16_t port, const std::vector<std::string>& target, uint32_t ttl, uint16_t flags) {
            Pkt p;
            p.header(0, flags, 0, 1, 0, 0);
            p.name({"FIDENNE Core", "_fidenne-core", "_tcp", "local"});
            p.u16(SRV);
            p.u16(0x8001);
            p.u32(ttl);
            Pkt rd;
            rd.u16(0); rd.u16(0); rd.u16(port);
            rd.name(target);
            p.u16(uint16_t(rd.b.size()));
            p.b.insert(p.b.end(), rd.b.begin(), rd.b.end());
            return p.b;
        };
        Message m;
        CHECK(parse_vec(srv_response(19420, {"other-host", "local"}, 120, 0x8400), m) && conflicts(svc, m));
        CHECK(parse_vec(srv_response(19420, {"FIDENNE-0123456789ABCDEF", "local"}, 120, 0x8400), m) && !conflicts(svc, m));   // ours, case differs
        CHECK(parse_vec(srv_response(19420, {"other-host", "local"}, 0, 0x8400), m) && !conflicts(svc, m));   // goodbye
        CHECK(parse_vec(srv_response(19420, {"other-host", "local"}, 120, 0), m) && !conflicts(svc, m));      // not a response
        // Our own announcement is no conflict.
        CHECK(parse_vec(announcement(svc, ifa, false), m) && !conflicts(svc, m));
        // A renamed instance no longer conflicts.
        ServiceInfo renamed = svc;
        renamed.instance = next_instance(svc.instance);
        CHECK(parse_vec(srv_response(19420, {"other-host", "local"}, 120, 0x8400), m) && !conflicts(renamed, m));

        auto other_probe = [&](uint16_t port) {
            Pkt p;
            p.header(0, 0, 1, 0, 1, 0);
            p.question({"FIDENNE Core", "_fidenne-core", "_tcp", "local"}, ANY, true);
            p.name({"FIDENNE Core", "_fidenne-core", "_tcp", "local"});
            p.u16(SRV);
            p.u16(1);
            p.u32(120);
            Pkt rd;
            rd.u16(0); rd.u16(0); rd.u16(port);
            rd.name({"fidenne-0123456789abcdef", "local"});
            p.u16(uint16_t(rd.b.size()));
            p.b.insert(p.b.end(), rd.b.begin(), rd.b.end());
            return p.b;
        };
        CHECK(parse_vec(other_probe(19421), m) && loses_tiebreak(svc, m));    // theirs is later: we wait
        CHECK(parse_vec(other_probe(19419), m) && !loses_tiebreak(svc, m));   // ours is later: we win
        CHECK(parse_vec(other_probe(19420), m) && !loses_tiebreak(svc, m));   // identical: our own
    }

    // ---- interface selection (fake getifaddrs list) ----
    {
        auto e = [](const char* name, unsigned idx, const char* ip, int prefix, bool up = true, bool mc = true) {
            IfEntry x;
            x.name = name; x.index = idx; x.ip = ip; x.prefix = prefix; x.up = up; x.multicast = mc;
            return x;
        };
        std::vector<IfEntry> list = {
            e("eth0", 2, "192.168.1.20", 24),
            e("eth0", 2, "fd12:3456::20", 64),
            e("eth0", 2, "fe80::1", 64),               // link-local: never bound
            e("docker0", 3, "172.17.0.1", 16),        // bridge, bound by the listener
            e("br-1a2b3c", 4, "172.18.0.1", 16),
            e("veth9f", 5, "10.88.0.1", 16),
            e("tailscale0", 6, "100.101.102.103", 32), // Tailscale class and name
            e("eth5", 7, "100.112.55.72", 32),         // CGNAT range on a plain name: Tailscale class
            e("eth1", 8, "10.0.0.5", 8, false),        // down
            e("eth2", 9, "10.1.0.5", 8, true, false),  // no multicast
            e("eth3", 10, "10.2.0.5", 8),              // not bound
            e("br0", 11, "192.168.50.2", 24),          // plain bridge (Unraid/QNAP LAN): allowed
            e("lo", 1, "127.0.0.1", 8),
        };
        std::vector<std::string> bound = {"192.168.1.20", "fd12:3456::20", "172.17.0.1", "172.18.0.1", "10.88.0.1",
                                          "100.101.102.103", "100.112.55.72", "10.0.0.5", "10.1.0.5", "192.168.50.2",
                                          "127.0.0.1"};
        auto links = select_links(list, bound);
        CHECK(links.size() == 2 && links.count(2) && links.count(11));
        CHECK(links.count(2) && links[2].addrs.v4.size() == 1 && links[2].addrs.v6.size() == 1 && links[2].nets.size() == 2);
        CHECK(!links.count(3) && !links.count(4) && !links.count(5) && !links.count(6) && !links.count(7));
        CHECK(excluded_ifname("docker0") && excluded_ifname("br-abc") && excluded_ifname("veth1") && excluded_ifname("tailscale0")
              && excluded_ifname("utun3") && excluded_ifname("wg0") && excluded_ifname("virbr0"));
        CHECK(!excluded_ifname("eth0") && !excluded_ifname("br0") && !excluded_ifname("ovs_eth0") && !excluded_ifname("en0")
              && !excluded_ifname("wlan0") && !excluded_ifname("bond0"));
        CHECK(select_links(list, {}).empty());

        // On-link check for legacy unicast replies.
        const Link& l = links[2];
        uint8_t in4[4] = {192, 168, 1, 77}, out4[4] = {192, 168, 2, 77}, far4[4] = {8, 8, 8, 8};
        CHECK(on_link(l, in4, false));
        CHECK(!on_link(l, out4, false));
        CHECK(!on_link(l, far4, false));
        uint8_t ll6[16] = {0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 9};
        uint8_t ula6[16] = {0xfd, 0x12, 0x34, 0x56, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 9};
        uint8_t other6[16] = {0xfd, 0x99, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 9};
        uint8_t global6[16] = {0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 9};
        CHECK(on_link(l, ll6, true) && on_link(l, ula6, true));
        CHECK(!on_link(l, other6, true) && !on_link(l, global6, true));
        Link odd;   // /22 boundary
        odd.nets.push_back(Net{false, {10, 0, 4, 1}, 22});
        uint8_t a22[4] = {10, 0, 7, 255}, b22[4] = {10, 0, 8, 0};
        CHECK(on_link(odd, a22, false) && !on_link(odd, b22, false));
    }

    // ---- per-source reply budget ----
    {
        SourceLimiter lim(5, 10, 4);
        int ok = 0;
        for (int i = 0; i < 50; ++i) ok += lim.allow("192.168.1.9", 1000);   // burst at one instant
        CHECK(ok == 10);
        CHECK(!lim.allow("192.168.1.9", 1100));    // 0.5 token refilled
        CHECK(lim.allow("192.168.1.9", 1300));     // 1.5 tokens
        CHECK(lim.allow("192.168.1.10", 1300));    // other sources have their own bucket
        for (int i = 0; i < 10; ++i) lim.allow("10.0.0." + std::to_string(i), 2000 + i);
        CHECK(lim.tracked() == 4);                 // bounded
        int ok2 = 0;
        for (int t = 0; t < 10000; t += 10) ok2 += lim.allow("192.168.1.11", 5000 + t);   // 100 q/s for 10 s
        CHECK(ok2 >= 50 && ok2 <= 61);             // about 5/s + burst
    }

    // ---- malformed input ----
    {
        Message m;
        const uint8_t short_hdr[5] = {0, 0, 0, 0, 0};
        CHECK(!parse(short_hdr, sizeof short_hdr, m));
        Pkt loop;
        loop.header(0, 0, 1, 0, 0, 0);
        loop.b.push_back(0xC0); loop.b.push_back(12);   // points at itself
        loop.u16(PTR); loop.u16(1);
        CHECK(!parse(loop.b.data(), loop.b.size(), m));
        Pkt fwd;
        fwd.header(0, 0, 1, 0, 0, 0);
        fwd.b.push_back(0xC0); fwd.b.push_back(20);     // forward pointer
        fwd.u16(PTR); fwd.u16(1);
        fwd.b.insert(fwd.b.end(), 8, 0);
        CHECK(!parse(fwd.b.data(), fwd.b.size(), m));
        Pkt ext;
        ext.header(0, 0, 1, 0, 0, 0);
        ext.b.push_back(0x41); ext.b.push_back('a'); ext.b.push_back(0);   // 0x40 label type
        ext.u16(A); ext.u16(1);
        CHECK(!parse(ext.b.data(), ext.b.size(), m));
        Pkt counts;
        counts.header(0, 0, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF);
        CHECK(!parse(counts.b.data(), counts.b.size(), m));
        Pkt longname;   // > 255 bytes of wire name
        longname.header(0, 0, 1, 0, 0, 0);
        std::vector<std::string> labels(5, std::string(60, 'x'));
        longname.question(labels, A);
        CHECK(!parse(longname.b.data(), longname.b.size(), m));
        Pkt rdover;     // rdlength past the end
        rdover.header(0, 0x8400, 0, 1, 0, 0);
        rdover.name({"a", "local"});
        rdover.u16(TXT); rdover.u16(1); rdover.u32(10); rdover.u16(200);
        rdover.b.push_back(3);
        CHECK(!parse(rdover.b.data(), rdover.b.size(), m));
        Pkt badptr;     // PTR whose name runs past its rdlength
        badptr.header(0, 0x8400, 0, 1, 0, 0);
        badptr.name({"a", "local"});
        badptr.u16(PTR); badptr.u16(1); badptr.u32(10); badptr.u16(2);
        badptr.b.push_back(5); badptr.b.push_back('x'); badptr.b.push_back(0);
        CHECK(!parse(badptr.b.data(), badptr.b.size(), m));
        // Every truncation of a valid announcement is rejected without a crash.
        auto pkt = announcement(svc, ifa, false);
        int rejected = 0;
        for (size_t n = 0; n < pkt.size(); ++n) rejected += !parse(pkt.data(), n, m);
        CHECK(rejected == int(pkt.size()));
    }

    std::printf("mdns tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
