// SPDX-License-Identifier: Apache-2.0
// mDNS codec and answer logic (portable) plus the Linux responder (own code,
// no Avahi linking). macOS and Windows register through the OS instead
// (src/platform/mdns_{mac,win}.cpp).
#include "mdns.hpp"

#include "common/util.hpp"

#include <utf8proc.h>

#include <algorithm>
#include <cstring>

#include "net/iface.hpp"

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#endif

namespace fidenne::mdns {

namespace {

constexpr const char* kServicesEnum = "_services._dns-sd._udp.local";

char lower(char c) { return (c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : c; }

std::string lower_str(std::string s) {
    for (auto& c : s) c = lower(c);
    return s;
}

// A label in dotted form escapes '.' and '\' with a backslash, so an instance
// name may contain dots ("Core v1.2").
std::string escape_label(const std::string& l) {
    std::string o;
    for (char c : l) {
        if (c == '.' || c == '\\') o += '\\';
        o += c;
    }
    return o;
}

std::vector<std::string> split_name(const std::string& dotted) {
    std::vector<std::string> out;
    std::string cur;
    for (size_t i = 0; i < dotted.size(); ++i) {
        char c = dotted[i];
        if (c == '\\' && i + 1 < dotted.size()) { cur += dotted[++i]; continue; }
        if (c == '.') { if (!cur.empty()) out.push_back(cur); cur.clear(); continue; }
        cur += c;
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

// Uncompressed wire form of a dotted name.
std::string wire_name(const std::string& dotted) {
    std::string w;
    for (auto& l : split_name(dotted)) {
        w += char(uint8_t(std::min<size_t>(l.size(), 63)));
        w += l.substr(0, 63);
    }
    w += '\0';
    return w;
}

struct Reader {
    const uint8_t* d;
    size_t n;
    size_t pos = 0;
    bool u16(uint16_t& v) {
        if (n - pos < 2) return false;
        v = uint16_t(d[pos] << 8 | d[pos + 1]);
        pos += 2;
        return true;
    }
    bool u32(uint32_t& v) {
        if (n - pos < 4) return false;
        v = uint32_t(d[pos]) << 24 | uint32_t(d[pos + 1]) << 16 | uint32_t(d[pos + 2]) << 8 | d[pos + 3];
        pos += 4;
        return true;
    }
    // Reads a possibly compressed name at pos. Pointers must point strictly
    // backwards (no loops, no forward references); the expanded name stays
    // within 255 bytes of wire form.
    bool name(std::string& dotted, std::string* wire) {
        dotted.clear();
        if (wire) wire->clear();
        size_t p = pos;
        bool jumped = false;
        size_t wire_len = 0;
        int jumps = 0;
        while (true) {
            if (p >= n) return false;
            uint8_t len = d[p];
            if ((len & 0xC0) == 0xC0) {
                if (p + 1 >= n) return false;
                size_t target = size_t(len & 0x3F) << 8 | d[p + 1];
                if (target >= p || ++jumps > 64) return false;
                if (!jumped) pos = p + 2;
                jumped = true;
                p = target;
                continue;
            }
            if (len & 0xC0) return false;   // 0x40/0x80 label types are not allowed
            if (len == 0) {
                if (!jumped) pos = p + 1;
                if (wire) *wire += '\0';
                if (++wire_len > 255) return false;
                return true;
            }
            if (p + 1 + len > n) return false;
            wire_len += 1 + len;
            if (wire_len > 255) return false;
            std::string label(reinterpret_cast<const char*>(d + p + 1), len);
            if (!dotted.empty()) dotted += '.';
            dotted += escape_label(label);
            if (wire) { *wire += char(len); *wire += label; }
            p += 1 + len;
        }
    }
};

bool read_record(Reader& r, Record& rec) {
    std::string wire;
    if (!r.name(rec.name, nullptr)) return false;
    uint16_t cls = 0, rdlen = 0;
    if (!r.u16(rec.type) || !r.u16(cls) || !r.u32(rec.ttl) || !r.u16(rdlen)) return false;
    rec.flush = cls & 0x8000;
    rec.cls = cls & 0x7FFF;
    if (r.n - r.pos < rdlen) return false;
    size_t end = r.pos + rdlen;
    rec.rdata.clear();
    rec.target.clear();
    rec.port = 0;
    if (rec.type == PTR) {
        Reader sub{r.d, end, r.pos};
        if (!sub.name(rec.target, &wire) || sub.pos != end) return false;
        rec.rdata = wire;
    } else if (rec.type == SRV) {
        if (rdlen < 7) return false;
        rec.port = uint16_t(r.d[r.pos + 4] << 8 | r.d[r.pos + 5]);
        Reader sub{r.d, end, r.pos + 6};
        if (!sub.name(rec.target, &wire) || sub.pos != end) return false;
        rec.rdata.assign(reinterpret_cast<const char*>(r.d + r.pos), 6);
        rec.rdata += wire;
    } else {
        rec.rdata.assign(reinterpret_cast<const char*>(r.d + r.pos), rdlen);
    }
    r.pos = end;
    return true;
}

class Writer {
public:
    std::vector<uint8_t> b;
    void u8(uint8_t v) { b.push_back(v); }
    void u16(uint16_t v) { b.push_back(uint8_t(v >> 8)); b.push_back(uint8_t(v)); }
    void u32(uint32_t v) { u16(uint16_t(v >> 16)); u16(uint16_t(v)); }
    void raw(const std::string& s) { b.insert(b.end(), s.begin(), s.end()); }
    // Writes a name with suffix compression.
    void name(const std::string& dotted, bool compress = true) {
        auto labels = split_name(dotted);
        for (size_t i = 0; i < labels.size(); ++i) {
            std::string key;
            for (size_t j = i; j < labels.size(); ++j) {
                std::string l = lower_str(labels[j].substr(0, 63));
                key += char(uint8_t(l.size()));
                key += l;
            }
            if (compress) {
                for (auto& [k, off] : names_)
                    if (k == key) { u16(uint16_t(0xC000 | off)); return; }
                if (b.size() < 0x3FFF) names_.push_back({key, uint16_t(b.size())});
            }
            std::string l = labels[i].substr(0, 63);
            u8(uint8_t(l.size()));
            raw(l);
        }
        u8(0);
    }
private:
    std::vector<std::pair<std::string, uint16_t>> names_;
};

enum Rec { kEnumPtr, kPtr, kSrv, kTxt, kA, kAaaa };

struct Builder {
    Builder(const ServiceInfo& s, const IfaceAddrs& a) : svc(s), ifa(a) {}
    const ServiceInfo& svc;
    const IfaceAddrs& ifa;
    Writer w;
    uint16_t counts[4] = {0, 0, 0, 0};   // qd an ns ar
    uint32_t ttl_cap = 0xFFFFFFFF;
    bool goodbye = false, allow_flush = true;

    void header(uint16_t id, uint16_t flags) {
        w.u16(id);
        w.u16(flags);
        for (int i = 0; i < 4; ++i) w.u16(0);
    }
    void finish() {
        for (int i = 0; i < 4; ++i) {
            w.b[4 + i * 2] = uint8_t(counts[i] >> 8);
            w.b[5 + i * 2] = uint8_t(counts[i]);
        }
    }
    void question(const std::string& name, uint16_t type, bool qu) {
        w.name(name);
        w.u16(type);
        w.u16(uint16_t(qu ? 0x8001 : 0x0001));
        ++counts[0];
    }
    void rr_head(int section, const std::string& name, uint16_t type, bool flush, uint32_t ttl) {
        w.name(name);
        w.u16(type);
        w.u16(uint16_t((flush && allow_flush ? 0x8000 : 0) | 1));
        w.u32(goodbye ? 0 : std::min(ttl, ttl_cap));
        ++counts[section];
    }
    // rdlength placeholder, patched after the rdata is written.
    size_t rdlen_begin() { size_t at = w.b.size(); w.u16(0); return at; }
    void rdlen_end(size_t at) {
        size_t len = w.b.size() - at - 2;
        w.b[at] = uint8_t(len >> 8);
        w.b[at + 1] = uint8_t(len);
    }
    // Adds one logical record (A/AAAA expand to one RR per address).
    void add(int section, Rec r) {
        switch (r) {
            case kEnumPtr: {
                rr_head(section, kServicesEnum, PTR, false, kOtherTtl);
                size_t at = rdlen_begin();
                w.name(svc.service_name());
                rdlen_end(at);
                break;
            }
            case kPtr: {
                rr_head(section, svc.service_name(), PTR, false, kOtherTtl);
                size_t at = rdlen_begin();
                w.name(svc.instance_name());
                rdlen_end(at);
                break;
            }
            case kSrv: {
                rr_head(section, svc.instance_name(), SRV, true, kHostTtl);
                size_t at = rdlen_begin();
                w.u16(0);
                w.u16(0);
                w.u16(svc.port);
                w.name(svc.host_name(), false);   // RFC 2782: no compression in SRV target
                rdlen_end(at);
                break;
            }
            case kTxt: {
                rr_head(section, svc.instance_name(), TXT, true, kOtherTtl);
                std::string t = txt_rdata(svc);
                w.u16(uint16_t(t.size()));
                w.raw(t);
                break;
            }
            case kA:
                for (auto& a : ifa.v4) {
                    rr_head(section, svc.host_name(), A, true, kHostTtl);
                    w.u16(4);
                    w.b.insert(w.b.end(), a.begin(), a.end());
                }
                break;
            case kAaaa:
                for (auto& a : ifa.v6) {
                    rr_head(section, svc.host_name(), AAAA, true, kHostTtl);
                    w.u16(16);
                    w.b.insert(w.b.end(), a.begin(), a.end());
                }
                break;
        }
    }
};

std::string srv_rdata(const ServiceInfo& svc) {
    std::string r;
    r += '\0'; r += '\0'; r += '\0'; r += '\0';
    r += char(svc.port >> 8);
    r += char(svc.port & 0xFF);
    r += wire_name(svc.host_name());
    return r;
}

bool is_hex16(const std::string& s) {
    if (s.size() != 16) return false;
    for (char c : s)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}

} // namespace

bool name_equal(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (lower(a[i]) != lower(b[i])) return false;
    return true;
}

bool parse(const uint8_t* data, size_t size, Message& out) {
    out = Message{};
    Reader r{data, size};
    uint16_t qd = 0, an = 0, ns = 0, ar = 0;
    if (!r.u16(out.id) || !r.u16(out.flags) || !r.u16(qd) || !r.u16(an) || !r.u16(ns) || !r.u16(ar)) return false;
    // Each question needs at least 5 bytes and each record 11: reject counts
    // the data cannot hold before allocating anything.
    if (size_t(qd) * 5 + (size_t(an) + ns + ar) * 11 > size - 12) return false;
    for (uint16_t i = 0; i < qd; ++i) {
        Question q;
        uint16_t cls = 0;
        if (!r.name(q.name, nullptr) || !r.u16(q.type) || !r.u16(cls)) return false;
        q.unicast = cls & 0x8000;
        if ((cls & 0x7FFF) != 1 && (cls & 0x7FFF) != 255) continue;   // not class IN: ignore the question
        out.qd.push_back(std::move(q));
    }
    std::vector<Record>* sections[3] = {&out.an, &out.ns, &out.ar};
    uint16_t counts[3] = {an, ns, ar};
    for (int s = 0; s < 3; ++s)
        for (uint16_t i = 0; i < counts[s]; ++i) {
            Record rec;
            if (!read_record(r, rec)) return false;
            sections[s]->push_back(std::move(rec));
        }
    return true;
}

std::string ServiceInfo::service_name() const { return std::string(kServiceType) + ".local"; }
std::string ServiceInfo::instance_name() const { return escape_label(instance) + "." + service_name(); }
std::string ServiceInfo::host_name() const { return escape_label(host) + ".local"; }

bool valid_instance(const std::string& s) {
    // core_name (PROTOCOL.md §5.2): valid UTF-8 in NFC, 1-64 code points,
    // at most 63 bytes, no character of category Cc, Cf, Zl or Zp.
    if (s.empty() || s.size() > 63 || !utf8_valid(s)) return false;
    auto nfc = utf8_nfc(s);
    if (!nfc || *nfc != s) return false;
    const auto* p = reinterpret_cast<const utf8proc_uint8_t*>(s.data());
    utf8proc_ssize_t left = utf8proc_ssize_t(s.size());
    int points = 0;
    while (left > 0) {
        utf8proc_int32_t cp = 0;
        utf8proc_ssize_t n = utf8proc_iterate(p, left, &cp);
        if (n <= 0) return false;
        switch (utf8proc_category(cp)) {
            case UTF8PROC_CATEGORY_CC: case UTF8PROC_CATEGORY_CF:
            case UTF8PROC_CATEGORY_ZL: case UTF8PROC_CATEGORY_ZP: return false;
            default: break;
        }
        p += n;
        left -= n;
        ++points;
    }
    return points <= 64;
}

std::string next_instance(const std::string& s) {
    std::string base = s;
    int n = 1;
    // Strip an existing " (n)" suffix.
    if (base.size() >= 4 && base.back() == ')') {
        size_t open = base.rfind(" (");
        if (open != std::string::npos && open + 3 <= base.size() - 1) {
            std::string num = base.substr(open + 2, base.size() - open - 3);
            bool digits = !num.empty() && num.size() <= 6 &&
                          std::all_of(num.begin(), num.end(), [](char c) { return c >= '0' && c <= '9'; });
            if (digits) { n = std::stoi(num); base = base.substr(0, open); }
        }
    }
    std::string suffix = " (" + std::to_string(n + 1) + ")";
    // Never cut the user's name (PROTOCOL.md §8.1): fall back to the default.
    if (base.empty() || base.size() + suffix.size() > 63) base = kDefaultInstance;
    return base + suffix;
}

bool excluded_ifname(const std::string& n) {
    static const char* const kPrefixes[] = {"docker", "br-", "veth", "virbr", "vnet", "vmnet", "cni", "flannel", "cali",
                                            "podman", "lxc", "lxd", "kube", "tailscale", "utun", "wg", "zt", "tun", "tap",
                                            "ipsec", "ppp", "lo"};
    for (const char* p : kPrefixes)
        if (n.compare(0, std::strlen(p), p) == 0) return true;
    return false;
}

namespace {
bool ip_bytes(const std::string& ip, std::array<uint8_t, 16>& out, bool& v6) {
    out.fill(0);
    in_addr a4{};
    if (inet_pton(AF_INET, ip.c_str(), &a4) == 1) { std::memcpy(out.data(), &a4, 4); v6 = false; return true; }
    in6_addr a6{};
    if (inet_pton(AF_INET6, ip.c_str(), &a6) == 1) { std::memcpy(out.data(), &a6, 16); v6 = true; return true; }
    return false;
}

bool prefix_match(const uint8_t* a, const uint8_t* b, int bits) {
    int full = bits / 8, rest = bits % 8;
    if (std::memcmp(a, b, size_t(full)) != 0) return false;
    if (!rest) return true;
    uint8_t mask = uint8_t(0xFF << (8 - rest));
    return (a[full] & mask) == (b[full] & mask);
}
} // namespace

std::map<unsigned, Link> select_links(const std::vector<IfEntry>& entries, const std::vector<std::string>& bound) {
    std::map<unsigned, Link> out;
    for (auto& e : entries) {
        if (!e.up || !e.multicast || e.index == 0 || excluded_ifname(e.name)) continue;
        if (std::find(bound.begin(), bound.end(), e.ip) == bound.end()) continue;
        if (classify_ip(e.ip) != AddrClass::Lan) continue;
        Net net;
        if (!ip_bytes(e.ip, net.addr, net.v6)) continue;
        net.prefix = std::max(0, std::min(e.prefix, net.v6 ? 128 : 32));
        Link& l = out[e.index];
        l.name = e.name;
        if (net.v6) {
            std::array<uint8_t, 16> a;
            std::memcpy(a.data(), net.addr.data(), 16);
            l.addrs.v6.push_back(a);
        } else {
            std::array<uint8_t, 4> a;
            std::memcpy(a.data(), net.addr.data(), 4);
            l.addrs.v4.push_back(a);
        }
        l.nets.push_back(net);
    }
    for (auto& [idx, l] : out) {
        std::sort(l.addrs.v4.begin(), l.addrs.v4.end());
        std::sort(l.addrs.v6.begin(), l.addrs.v6.end());
    }
    return out;
}

bool on_link(const Link& l, const uint8_t* addr, bool v6) {
    if (v6 && addr[0] == 0xFE && (addr[1] & 0xC0) == 0x80) return true;   // fe80::/10
    for (auto& n : l.nets)
        if (n.v6 == v6 && n.prefix > 0 && prefix_match(addr, n.addr.data(), n.prefix)) return true;
    return false;
}

bool SourceLimiter::allow(const std::string& src, int64_t now) {
    auto it = buckets_.find(src);
    if (it == buckets_.end()) {
        if (buckets_.size() >= max_) {
            auto stale = buckets_.begin();
            for (auto i = buckets_.begin(); i != buckets_.end(); ++i)
                if (i->second.last_ms < stale->second.last_ms) stale = i;
            buckets_.erase(stale);
        }
        it = buckets_.emplace(src, Bucket{burst_, now}).first;
    }
    Bucket& b = it->second;
    b.tokens = std::min(burst_, b.tokens + double(now - b.last_ms) * rate_ / 1000.0);
    b.last_ms = now;
    if (b.tokens < 1) return false;
    b.tokens -= 1;
    return true;
}

bool set_identity(ServiceInfo& svc, const std::string& core_id) {
    std::string id = lower_str(core_id.substr(0, 16));
    if (!is_hex16(id)) return false;
    svc.id16 = id;
    svc.host = "fidenne-" + id;
    return true;
}

std::string txt_rdata(const ServiceInfo& svc) {
    std::string out;
    for (const std::string& kv : {std::string("v=1"), "id=" + svc.id16, "st=" + svc.st, "ht=" + svc.ht}) {
        out += char(uint8_t(kv.size()));
        out += kv;
    }
    return out;
}

std::vector<std::string> txt_strings(const std::string& rdata) {
    std::vector<std::string> out;
    size_t p = 0;
    while (p < rdata.size()) {
        size_t len = uint8_t(rdata[p]);
        if (p + 1 + len > rdata.size()) break;
        out.push_back(rdata.substr(p + 1, len));
        p += 1 + len;
    }
    return out;
}

std::vector<uint8_t> announcement(const ServiceInfo& svc, const IfaceAddrs& ifa, bool goodbye) {
    Builder b{svc, ifa};
    b.goodbye = goodbye;
    b.header(0, 0x8400);
    for (Rec r : {kEnumPtr, kPtr, kSrv, kTxt, kA, kAaaa}) b.add(1, r);
    b.finish();
    return b.w.b;
}

std::vector<uint8_t> probe(const ServiceInfo& svc, const IfaceAddrs& ifa) {
    Builder b{svc, ifa};
    b.allow_flush = false;
    b.header(0, 0);
    b.question(svc.instance_name(), ANY, true);
    b.question(svc.host_name(), ANY, true);
    for (Rec r : {kSrv, kTxt, kA, kAaaa}) b.add(2, r);
    b.finish();
    return b.w.b;
}

Reply answer(const ServiceInfo& svc, const IfaceAddrs& ifa, const Message& q, bool legacy) {
    Reply rep;
    if (q.response() || (q.flags & 0x7800)) return rep;   // only standard queries
    bool want[6] = {false, false, false, false, false, false};
    const std::string service = svc.service_name(), inst = svc.instance_name(), host = svc.host_name();
    for (auto& qu : q.qd) {
        bool any = qu.type == ANY;
        if (name_equal(qu.name, kServicesEnum) && (any || qu.type == PTR)) want[kEnumPtr] = true;
        if (name_equal(qu.name, service) && (any || qu.type == PTR)) want[kPtr] = true;
        if (name_equal(qu.name, inst)) {
            if (any || qu.type == SRV) want[kSrv] = true;
            if (any || qu.type == TXT) want[kTxt] = true;
        }
        if (name_equal(qu.name, host)) {
            if ((any || qu.type == A) && !ifa.v4.empty()) want[kA] = true;
            if ((any || qu.type == AAAA) && !ifa.v6.empty()) want[kAaaa] = true;
        }
    }
    // Known-answer suppression (RFC 6762 §7.1): the querier already holds the
    // record with at least half its TTL left.
    auto known = [&](const std::string& name, uint16_t type, const std::string& rdata, uint32_t ttl) {
        for (auto& r : q.an)
            if (r.type == type && name_equal(r.name, name) && lower_str(r.rdata) == lower_str(rdata) && r.ttl >= ttl / 2)
                return true;
        return false;
    };
    if (want[kEnumPtr] && known(kServicesEnum, PTR, wire_name(service), kOtherTtl)) want[kEnumPtr] = false;
    if (want[kPtr] && known(service, PTR, wire_name(inst), kOtherTtl)) want[kPtr] = false;
    if (want[kSrv] && known(inst, SRV, srv_rdata(svc), kHostTtl)) want[kSrv] = false;
    if (want[kTxt] && known(inst, TXT, txt_rdata(svc), kOtherTtl)) want[kTxt] = false;
    bool anything = false;
    for (bool w : want) anything |= w;
    if (!anything) return rep;

    Builder b{svc, ifa};
    if (legacy) {
        b.ttl_cap = 10;
        b.allow_flush = false;
        b.header(q.id, 0x8400);
        for (auto& qu : q.qd) b.question(qu.name, qu.type, false);
    } else {
        b.header(0, 0x8400);
    }
    bool extra[6] = {false, false, false, false, false, false};
    for (int r = 0; r < 6; ++r)
        if (want[r]) b.add(1, Rec(r));
    if (want[kPtr]) extra[kSrv] = extra[kTxt] = true;
    if (want[kPtr] || want[kSrv]) extra[kA] = extra[kAaaa] = true;
    for (int r = kSrv; r <= kAaaa; ++r)
        if (extra[r] && !want[r]) b.add(3, Rec(r));
    b.finish();
    rep.mode = legacy ? ReplyMode::Unicast : ReplyMode::Multicast;
    rep.packet = std::move(b.w.b);
    return rep;
}

bool conflicts(const ServiceInfo& svc, const Message& m) {
    if (!m.response()) return false;
    const std::string inst = svc.instance_name();
    const std::string ours = lower_str(srv_rdata(svc));
    for (auto* sec : {&m.an, &m.ar})
        for (auto& r : *sec)
            if (r.type == SRV && r.ttl > 0 && name_equal(r.name, inst) && lower_str(r.rdata) != ours) return true;
    return false;
}

bool loses_tiebreak(const ServiceInfo& svc, const Message& m) {
    if (m.response()) return false;
    const std::string inst = svc.instance_name();
    bool asks = false;
    for (auto& q : m.qd) asks |= name_equal(q.name, inst);
    if (!asks) return false;
    const std::string ours = srv_rdata(svc);
    for (auto& r : m.ns)
        if (r.type == SRV && name_equal(r.name, inst)) {
            if (r.rdata == ours) continue;   // our own probe looped back
            return std::lexicographical_compare(
                reinterpret_cast<const uint8_t*>(ours.data()), reinterpret_cast<const uint8_t*>(ours.data()) + ours.size(),
                reinterpret_cast<const uint8_t*>(r.rdata.data()), reinterpret_cast<const uint8_t*>(r.rdata.data()) + r.rdata.size());
        }
    return false;
}

} // namespace fidenne::mdns

// ---------------------------------------------------------------------------
// Linux responder. macOS and Windows provide Advertiser in src/platform/.
#if defined(__linux__)

#include "common/log.hpp"
#include "net/tls.hpp"

#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <fcntl.h>
#include <ifaddrs.h>
#include <map>
#include <mutex>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <random>
#include <set>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace fidenne::mdns {

namespace {

const char* kGroup4 = "224.0.0.251";
const char* kGroup6 = "ff02::fb";

struct Iface {
    std::string name;
    IfaceAddrs addrs;
    Link link;                // subnets for the on-link check
    in_addr v4src{};          // address used for IPv4 membership and IP_MULTICAST_IF
    bool v4 = false, v6 = false;
    std::vector<uint8_t> last_packet;   // last multicast answer (1-second rule)
    int64_t last_ms = 0;
};

bool same_addrs(const IfaceAddrs& a, const IfaceAddrs& b) { return a.v4 == b.v4 && a.v6 == b.v6; }

int open_socket(int family) {
    int fd = ::socket(family, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return -1;
    int one = 1, ttl = 255, zero = 0;
    // Share 5353 with Avahi / mDNSResponder (C-06 acceptance).
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#ifdef SO_REUSEPORT
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
#endif
    int rc;
    if (family == AF_INET) {
        ::setsockopt(fd, IPPROTO_IP, IP_PKTINFO, &one, sizeof one);
        ::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
        ::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_LOOP, &one, sizeof one);
#ifdef IP_MULTICAST_ALL
        // Only groups this socket joined (not every group on the host).
        ::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_ALL, &zero, sizeof zero);
#endif
        // Bound to the group address, not the wildcard: unicast to 5353 never
        // reaches us. The kernel still picks a unicast source address.
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_port = htons(kPort);
        inet_pton(AF_INET, kGroup4, &sa.sin_addr);
        rc = ::bind(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa);
    } else {
        ::setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof one);
        ::setsockopt(fd, IPPROTO_IPV6, IPV6_RECVPKTINFO, &one, sizeof one);
        ::setsockopt(fd, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, &ttl, sizeof ttl);
        ::setsockopt(fd, IPPROTO_IPV6, IPV6_MULTICAST_LOOP, &one, sizeof one);
#ifdef IPV6_MULTICAST_ALL
        ::setsockopt(fd, IPPROTO_IPV6, IPV6_MULTICAST_ALL, &zero, sizeof zero);
#endif
        // A link-scope group cannot be bound without a scope; packets whose
        // destination is not ff02::fb are dropped in recv (IPV6_PKTINFO).
        sockaddr_in6 sa{};
        sa.sin6_family = AF_INET6;
        sa.sin6_port = htons(kPort);
        sa.sin6_addr = in6addr_any;
        rc = ::bind(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa);
    }
    if (rc != 0) {
        int e = errno;
        ::close(fd);
        errno = e;
        return -1;
    }
    return fd;
}

} // namespace

struct Advertiser::Impl {
    Options o;
    ServiceInfo svc;
    mutable std::mutex mu;   // svc.instance for instance()
    int fd4 = -1, fd6 = -1;
    int wake[2] = {-1, -1};
    std::thread th;
    std::atomic<bool> stopping{false};
    bool running = false;
    std::map<int, Iface> ifs;   // ifindex -> interface

    enum class State { Idle, Probing, Announcing, Running } state = State::Idle;
    int step = 0;
    int64_t next_step_ms = 0, next_refresh_ms = 0;
    int conflicts_in_window = 0;
    int64_t conflict_window_ms = 0;
    std::mt19937 rng{std::random_device{}()};
    SourceLimiter limiter;   // replies per source address: 5/s, burst 10
    int64_t dropped_offlink = 0, dropped_limited = 0, next_drop_log_ms = 0;

    void loop();
    void refresh(int64_t now);
    void tick(int64_t now);
    void recv_one(int fd, int family, int64_t now);
    void send_mc(int idx, Iface& f, const std::vector<uint8_t>& pkt);
    void send_all(bool probe_pkt, bool goodbye);
    void join(int idx, Iface& f, bool on);
    void restart_probe(int64_t now, int64_t delay_ms);
    void rename(int64_t now);
};

Advertiser::Advertiser(Options opts) : impl_(std::make_unique<Impl>()) { impl_->o = std::move(opts); }
Advertiser::~Advertiser() { stop(); }

std::string Advertiser::instance() const {
    std::lock_guard<std::mutex> g(impl_->mu);
    return impl_->svc.instance;
}

bool Advertiser::start() {
    Impl& m = *impl_;
    if (m.running) return true;
    if (!m.o.enabled) { log::info("mdns_disabled"); return false; }
    m.svc.port = m.o.port;
    m.svc.ht = m.o.host_type == "app" ? "app" : "headless";
    m.svc.instance = valid_instance(m.o.instance) ? m.o.instance : kDefaultInstance;
    if (!valid_instance(m.o.instance)) log::warn("mdns_instance_invalid");
    if (!set_identity(m.svc, m.o.core_id)) { log::error("mdns_identity_invalid"); return false; }
    m.fd4 = open_socket(AF_INET);
    if (m.fd4 < 0) { log::error("mdns_socket_failed", {{"family", std::string("ipv4")}, {"errno", int64_t(errno)}}); return false; }
    if (::pipe2(m.wake, O_CLOEXEC | O_NONBLOCK) != 0) { ::close(m.fd4); m.fd4 = -1; return false; }
    m.stopping = false;
    m.running = true;
    m.th = std::thread([&m] { m.loop(); });
    log::info("mdns_started", {{"port", int64_t(m.svc.port)}, {"ht", m.svc.ht}});
    return true;
}

void Advertiser::stop() {
    Impl& m = *impl_;
    if (!m.running) return;
    m.stopping = true;
    char c = 1;
    (void)!::write(m.wake[1], &c, 1);
    if (m.th.joinable()) m.th.join();
    if (m.fd4 >= 0) ::close(m.fd4);
    if (m.fd6 >= 0) ::close(m.fd6);
    ::close(m.wake[0]);
    ::close(m.wake[1]);
    m.fd4 = m.fd6 = m.wake[0] = m.wake[1] = -1;
    m.running = false;
}

void Advertiser::Impl::join(int idx, Iface& f, bool on) {
    if (!f.addrs.v4.empty() && (on != f.v4)) {
        ip_mreq mr{};
        inet_pton(AF_INET, kGroup4, &mr.imr_multiaddr);
        mr.imr_interface = f.v4src;
        int rc = ::setsockopt(fd4, IPPROTO_IP, on ? IP_ADD_MEMBERSHIP : IP_DROP_MEMBERSHIP, &mr, sizeof mr);
        if (on && rc != 0) log::warn("mdns_join_failed", {{"family", std::string("ipv4")}, {"errno", int64_t(errno)}});
        f.v4 = on && rc == 0;
        if (!on) f.v4 = false;
    }
    if (!f.addrs.v6.empty() && (on != f.v6)) {
        if (on && fd6 < 0) {
            fd6 = open_socket(AF_INET6);
            if (fd6 < 0) log::warn("mdns_socket_failed", {{"family", std::string("ipv6")}, {"errno", int64_t(errno)}});
        }
        if (fd6 >= 0) {
            ipv6_mreq mr{};
            inet_pton(AF_INET6, kGroup6, &mr.ipv6mr_multiaddr);
            mr.ipv6mr_interface = unsigned(idx);
            int rc = ::setsockopt(fd6, IPPROTO_IPV6, on ? IPV6_JOIN_GROUP : IPV6_LEAVE_GROUP, &mr, sizeof mr);
            if (on && rc != 0) log::warn("mdns_join_failed", {{"family", std::string("ipv6")}, {"errno", int64_t(errno)}});
            f.v6 = on && rc == 0;
        }
        if (!on) f.v6 = false;
    }
}

void Advertiser::Impl::send_mc(int idx, Iface& f, const std::vector<uint8_t>& pkt) {
    if (f.v4) {
        ::setsockopt(fd4, IPPROTO_IP, IP_MULTICAST_IF, &f.v4src, sizeof f.v4src);
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_port = htons(kPort);
        inet_pton(AF_INET, kGroup4, &to.sin_addr);
        if (::sendto(fd4, pkt.data(), pkt.size(), 0, reinterpret_cast<sockaddr*>(&to), sizeof to) < 0)
            log::debug("mdns_send_failed", {{"family", std::string("ipv4")}, {"errno", int64_t(errno)}});
    }
    if (f.v6 && fd6 >= 0) {
        unsigned ui = unsigned(idx);
        ::setsockopt(fd6, IPPROTO_IPV6, IPV6_MULTICAST_IF, &ui, sizeof ui);
        sockaddr_in6 to{};
        to.sin6_family = AF_INET6;
        to.sin6_port = htons(kPort);
        to.sin6_scope_id = ui;
        inet_pton(AF_INET6, kGroup6, &to.sin6_addr);
        if (::sendto(fd6, pkt.data(), pkt.size(), 0, reinterpret_cast<sockaddr*>(&to), sizeof to) < 0)
            log::debug("mdns_send_failed", {{"family", std::string("ipv6")}, {"errno", int64_t(errno)}});
    }
}

void Advertiser::Impl::send_all(bool probe_pkt, bool goodbye) {
    ServiceInfo s;
    {
        std::lock_guard<std::mutex> g(mu);
        s = svc;
    }
    for (auto& [idx, f] : ifs) send_mc(idx, f, probe_pkt ? probe(s, f.addrs) : announcement(s, f.addrs, goodbye));
}

void Advertiser::Impl::restart_probe(int64_t now, int64_t delay_ms) {
    state = State::Probing;
    step = 0;
    next_step_ms = now + delay_ms;
}

void Advertiser::Impl::rename(int64_t now) {
    if (now - conflict_window_ms > 10000) { conflict_window_ms = now; conflicts_in_window = 0; }
    ++conflicts_in_window;
    {
        std::lock_guard<std::mutex> g(mu);
        svc.instance = next_instance(svc.instance);
    }
    log::warn("mdns_conflict_renamed", {{"count", int64_t(conflicts_in_window)}});
    // RFC 6762 §8.1: after 15 conflicts within 10 s wait 5 s before probing.
    restart_probe(now, conflicts_in_window > 15 ? 5000 : 0);
}

void Advertiser::Impl::refresh(int64_t now) {
    std::vector<std::string> bound = o.bound_ips ? o.bound_ips() : std::vector<std::string>{};
    std::vector<IfEntry> entries;
    ifaddrs* list = nullptr;
    if (!bound.empty() && ::getifaddrs(&list) == 0) {
        for (ifaddrs* i = list; i; i = i->ifa_next) {
            if (!i->ifa_addr || !i->ifa_name) continue;
            int fam = i->ifa_addr->sa_family;
            if (fam != AF_INET && fam != AF_INET6) continue;
            IfEntry e;
            e.name = i->ifa_name;
            e.index = if_nametoindex(i->ifa_name);
            e.up = i->ifa_flags & IFF_UP;
            e.multicast = i->ifa_flags & IFF_MULTICAST;
            e.ip = sockaddr_ip(i->ifa_addr);
            if (i->ifa_netmask) {
                const uint8_t* m = fam == AF_INET
                    ? reinterpret_cast<const uint8_t*>(&reinterpret_cast<sockaddr_in*>(i->ifa_netmask)->sin_addr)
                    : reinterpret_cast<const uint8_t*>(&reinterpret_cast<sockaddr_in6*>(i->ifa_netmask)->sin6_addr);
                for (int b = 0; b < (fam == AF_INET ? 4 : 16); ++b) e.prefix += __builtin_popcount(m[b]);
            }
            entries.push_back(std::move(e));
        }
        ::freeifaddrs(list);
    }
    // LAN-class listener addresses on eligible interfaces only (PLAN §6.1).
    std::map<int, Iface> next;
    for (auto& [idx, l] : select_links(entries, bound)) {
        Iface& f = next[int(idx)];
        f.name = l.name;
        f.addrs = l.addrs;
        f.link = l;
        if (!l.addrs.v4.empty()) std::memcpy(&f.v4src, l.addrs.v4[0].data(), 4);
    }
    ServiceInfo s;
    {
        std::lock_guard<std::mutex> g(mu);
        s = svc;
    }
    // Vanished or changed interfaces: goodbye with the old addresses, leave.
    bool changed = false;
    for (auto it = ifs.begin(); it != ifs.end();) {
        auto n = next.find(it->first);
        if (n == next.end() || !same_addrs(n->second.addrs, it->second.addrs)) {
            if (state == State::Running || state == State::Announcing) send_mc(it->first, it->second, announcement(s, it->second.addrs, true));
            join(it->first, it->second, false);
            it = ifs.erase(it);
            changed = true;
        } else ++it;
    }
    bool added = false;
    for (auto& [idx, f] : next) {
        if (ifs.count(idx)) continue;
        Iface nf = f;
        join(idx, nf, true);
        if (!nf.v4 && !nf.v6) continue;   // retried at the next refresh
        ifs[idx] = nf;
        added = true;
        if (state == State::Running) send_mc(idx, ifs[idx], announcement(s, nf.addrs, false));
    }
    if (changed || added) log::info("mdns_interfaces", {{"count", int64_t(ifs.size())}});
    // TXT st follows the owner state.
    std::string st = (o.claimed && o.claimed()) ? "ready" : "unclaimed";
    if (st != s.st) {
        {
            std::lock_guard<std::mutex> g(mu);
            svc.st = st;
        }
        log::info("mdns_state", {{"st", st}});
        if (state == State::Running || state == State::Announcing) { state = State::Announcing; step = 0; next_step_ms = now; }
    }
    if (state == State::Idle && !ifs.empty()) {
        std::uniform_int_distribution<int> d(0, 250);
        restart_probe(now, d(rng));   // RFC 6762 §8.1: random 0-250 ms before the first probe
    }
    if (ifs.empty() && state != State::Idle) state = State::Idle;
}

void Advertiser::Impl::tick(int64_t now) {
    if (now < next_step_ms || ifs.empty()) return;
    if (state == State::Probing) {
        if (step < 3) {
            send_all(true, false);
            ++step;
            next_step_ms = now + 250;
        } else {
            state = State::Announcing;
            step = 0;
            next_step_ms = now;
        }
    }
    if (state == State::Announcing && now >= next_step_ms) {
        send_all(false, false);
        if (++step >= 2) {
            state = State::Running;
            log::info("mdns_announced", {{"interfaces", int64_t(ifs.size())}});
        } else {
            next_step_ms = now + 1000;
        }
    }
}

void Advertiser::Impl::recv_one(int fd, int family, int64_t now) {
    uint8_t buf[9000];
    sockaddr_storage src{};
    union { cmsghdr align; char buf[256]; } cbuf;   // cmsghdr-aligned control buffer
    iovec iov{buf, sizeof buf};
    msghdr mh{};
    mh.msg_name = &src;
    mh.msg_namelen = sizeof src;
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    mh.msg_control = cbuf.buf;
    mh.msg_controllen = sizeof cbuf.buf;
    ssize_t n = ::recvmsg(fd, &mh, 0);
    if (n <= 0 || (mh.msg_flags & MSG_TRUNC)) return;
    int idx = -1;
    bool to_group = false;
    for (cmsghdr* c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c)) {
        if (family == AF_INET && c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_PKTINFO) {
            in_pktinfo pi;
            std::memcpy(&pi, CMSG_DATA(c), sizeof pi);
            idx = pi.ipi_ifindex;
            in_addr g{};
            inet_pton(AF_INET, kGroup4, &g);
            to_group = pi.ipi_addr.s_addr == g.s_addr;
        } else if (family == AF_INET6 && c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_PKTINFO) {
            in6_pktinfo pi;
            std::memcpy(&pi, CMSG_DATA(c), sizeof pi);
            idx = int(pi.ipi6_ifindex);
            in6_addr g{};
            inet_pton(AF_INET6, kGroup6, &g);
            to_group = std::memcmp(&pi.ipi6_addr, &g, sizeof g) == 0;
        }
    }
    auto it = ifs.find(idx);
    if (it == ifs.end() || !to_group) return;   // not a bound interface, or not sent to the group
    Message m;
    if (!parse(buf, size_t(n), m)) return;
    uint16_t sport = family == AF_INET ? ntohs(reinterpret_cast<sockaddr_in*>(&src)->sin_port)
                                       : ntohs(reinterpret_cast<sockaddr_in6*>(&src)->sin6_port);
    ServiceInfo s;
    {
        std::lock_guard<std::mutex> g(mu);
        s = svc;
    }
    if (m.response()) {
        if (state != State::Idle && conflicts(s, m)) {
            if (state == State::Probing) rename(now);
            else { log::warn("mdns_conflict_reprobe"); restart_probe(now, 0); }   // RFC 6762 §9
        }
        return;
    }
    if (state == State::Probing) {
        if (loses_tiebreak(s, m)) { log::info("mdns_tiebreak_lost"); restart_probe(now, 1000); }
        return;   // no answers for names we do not own yet
    }
    if (state == State::Idle) return;
    bool legacy = sport != kPort;
    if (legacy) {
        // RFC 6762 §11: never send a unicast reply off the link (reflection).
        const uint8_t* sa = family == AF_INET
            ? reinterpret_cast<const uint8_t*>(&reinterpret_cast<sockaddr_in*>(&src)->sin_addr)
            : reinterpret_cast<const uint8_t*>(&reinterpret_cast<sockaddr_in6*>(&src)->sin6_addr);
        if (!on_link(it->second.link, sa, family == AF_INET6)) { ++dropped_offlink; return; }
    }
    Reply r = answer(s, it->second.addrs, m, legacy);
    if (r.mode == ReplyMode::None) return;
    if (!limiter.allow(sockaddr_ip(&src), now)) { ++dropped_limited; return; }
    if (r.mode == ReplyMode::Unicast) {
        ::sendto(fd, r.packet.data(), r.packet.size(), 0, reinterpret_cast<sockaddr*>(&src), mh.msg_namelen);
    } else if (r.mode == ReplyMode::Multicast) {
        Iface& f = it->second;
        // One-second rule (RFC 6762 §6): the same answer is not multicast
        // twice within a second on one link; probes are answered at once.
        if (m.ns.empty() && r.packet == f.last_packet && now - f.last_ms < 1000) return;
        f.last_packet = r.packet;
        f.last_ms = now;
        send_mc(idx, f, r.packet);
    }
}

void Advertiser::Impl::loop() {
    next_refresh_ms = 0;
    while (!stopping) {
        int64_t now = mono_ms();
        if (now >= next_refresh_ms) {
            refresh(now);
            next_refresh_ms = now + int64_t(std::max(1, o.refresh_sec)) * 1000;
            if ((dropped_offlink || dropped_limited) && now >= next_drop_log_ms) {
                log::warn("mdns_queries_dropped", {{"offlink", dropped_offlink}, {"rate_limited", dropped_limited}});
                dropped_offlink = dropped_limited = 0;
                next_drop_log_ms = now + 60000;
            }
        }
        tick(now);
        int64_t wake_at = next_refresh_ms;
        if (state == State::Probing || state == State::Announcing) wake_at = std::min(wake_at, next_step_ms);
        int timeout = int(std::max<int64_t>(0, std::min<int64_t>(wake_at - mono_ms(), 60000)));
        pollfd pf[3] = {{wake[0], POLLIN, 0}, {fd4, POLLIN, 0}, {fd6, POLLIN, 0}};
        int nf = fd6 >= 0 ? 3 : 2;
        int r = ::poll(pf, nf, timeout);
        if (r <= 0) continue;
        if (pf[0].revents) break;
        now = mono_ms();
        for (int i = 0; i < 32 && (pf[1].revents & POLLIN); ++i) {
            pollfd p{fd4, POLLIN, 0};
            if (::poll(&p, 1, 0) <= 0) break;
            recv_one(fd4, AF_INET, now);
        }
        if (nf == 3)
            for (int i = 0; i < 32 && (pf[2].revents & POLLIN); ++i) {
                pollfd p{fd6, POLLIN, 0};
                if (::poll(&p, 1, 0) <= 0) break;
                recv_one(fd6, AF_INET6, now);
            }
    }
    // Withdraw on stop (PROTOCOL.md §8.1).
    if (state == State::Running || state == State::Announcing) send_all(false, true);
    for (auto& [idx, f] : ifs) join(idx, f, false);
    ifs.clear();
    log::info("mdns_withdrawn");
}

} // namespace fidenne::mdns

#elif !defined(__APPLE__) && !defined(_WIN32)

#include "common/log.hpp"

namespace fidenne::mdns {
struct Advertiser::Impl { Options o; };
Advertiser::Advertiser(Options opts) : impl_(std::make_unique<Impl>()) { impl_->o = std::move(opts); }
Advertiser::~Advertiser() = default;
bool Advertiser::start() { log::warn("mdns_unsupported_platform"); return false; }
void Advertiser::stop() {}
std::string Advertiser::instance() const { return impl_->o.instance; }
} // namespace fidenne::mdns

#endif
