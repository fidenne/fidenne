// SPDX-License-Identifier: Apache-2.0
#include "iface.hpp"
#include "platform/ifaces.hpp"

#include <cstring>
#include <map>
#if defined(_WIN32)
// C-08: Winsock address helpers; adapters come from the platform layer with
// their network category (Private / Domain only, PLAN §2b).
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>

#include "tls.hpp"
#endif

namespace fidenne {

namespace {

#if !defined(_WIN32)
bool is_tailscale_v6(const std::string& ip) {
    in6_addr a6{};
    if (inet_pton(AF_INET6, ip.c_str(), &a6) != 1) return false;
    const uint8_t* b = a6.s6_addr;
    return b[0] == 0xfd && b[1] == 0x7a && b[2] == 0x11 && b[3] == 0x5c && b[4] == 0xa1 && b[5] == 0xe0;
}
#endif

#if defined(__linux__)
bool is_docker_iface(const std::string& name) {
    if (name == "docker0") return true;
    if (name.rfind("veth", 0) == 0) return true;
    if (name.size() == 15 && name.compare(0, 3, "br-") == 0) {
        for (size_t i = 3; i < name.size(); ++i) {
            char c = name[i];
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return false;
        }
        return true;
    }
    return false;
}
#endif

} // namespace

AddrClass classify_ip(const std::string& ip) {
    in_addr a4{};
    if (inet_pton(AF_INET, ip.c_str(), &a4) == 1) {
        uint32_t v = ntohl(a4.s_addr);
        if ((v >> 24) == 127) return AddrClass::Loopback;
        if ((v >> 24) == 10) return AddrClass::Lan;
        if ((v >> 20) == (0xAC10u >> 4)) return AddrClass::Lan;          // 172.16.0.0/12
        if ((v >> 16) == 0xC0A8u) return AddrClass::Lan;                 // 192.168.0.0/16
        if ((v >> 22) == (0x6440u >> 6)) return AddrClass::Tailscale;    // 100.64.0.0/10
        return AddrClass::Other;
    }
    in6_addr a6{};
    if (inet_pton(AF_INET6, ip.c_str(), &a6) == 1) {
        const uint8_t* b = a6.s6_addr;
        if (IN6_IS_ADDR_LOOPBACK(&a6)) return AddrClass::Loopback;
        if (IN6_IS_ADDR_V4MAPPED(&a6)) {
            char v4[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, b + 12, v4, sizeof v4);
            return classify_ip(v4);
        }
        // Tailscale ULA fd7a:115c:a1e0::/48 (checked before generic ULA)
        if (b[0] == 0xfd && b[1] == 0x7a && b[2] == 0x11 && b[3] == 0x5c && b[4] == 0xa1 && b[5] == 0xe0) return AddrClass::Tailscale;
        if ((b[0] & 0xFE) == 0xFC) return AddrClass::Lan;                 // fc00::/7 ULA
        return AddrClass::Other;                                          // incl. link-local and global
    }
    return AddrClass::Other;
}

const char* addr_class_name(AddrClass c) {
    switch (c) {
        case AddrClass::Lan: return "lan";
        case AddrClass::Tailscale: return "tailscale";
        case AddrClass::Loopback: return "loopback";
        default: return "other";
    }
}

bool is_tailscale_iface(const std::string& name, const std::vector<std::string>& ips_of_iface) {
    // The hook is compiled into the platform layer (FIDENNE_TEST_HOOKS); release builds ignore the variable.
    if (platform::test_ts_iface_hook(name)) return true;
#if defined(_WIN32)
    return name.rfind("Tailscale", 0) == 0;
#else
    if (name.rfind("tailscale", 0) == 0) return true;
    if (name.rfind("utun", 0) != 0) return false;
    for (const auto& ip : ips_of_iface)
        if (is_tailscale_v6(ip)) return true;
    return false;
#endif
}

std::vector<LocalAddr> pick_addrs(const std::vector<IfaceIp>& in, bool include_tailscale) {
    std::map<std::string, std::vector<std::string>> by_if;
    for (const auto& e : in) by_if[e.ifname].push_back(e.ip);
#if defined(__linux__)
    bool other_lan = false;
    for (const auto& e : in)
        if (!is_docker_iface(e.ifname) && classify_ip(e.ip) == AddrClass::Lan) { other_lan = true; break; }
#endif
    std::vector<LocalAddr> out;
    for (const auto& e : in) {
#if defined(__linux__)
        if (other_lan && is_docker_iface(e.ifname)) continue;
#endif
        AddrClass c = classify_ip(e.ip);
        if (c != AddrClass::Lan) {
            if (!include_tailscale || c != AddrClass::Tailscale) continue;
            auto it = by_if.find(e.ifname);
            if (it == by_if.end() || !is_tailscale_iface(e.ifname, it->second)) continue;
        }
        bool dup = false;
        for (const auto& o : out) if (o.ip == e.ip) { dup = true; break; }
        if (!dup) out.push_back({e.ip, e.ifname, c});
    }
    return out;
}

#if defined(_WIN32)
std::vector<LocalAddr> eligible_local_addrs(bool include_tailscale) {
    std::vector<IfaceIp> in;
    for (const auto& a : platform::serving_iface_addrs()) in.push_back({a.name, a.ip});   // Public / unidentified networks never bind
    return pick_addrs(in, include_tailscale);
}
#else
std::vector<LocalAddr> eligible_local_addrs(bool include_tailscale) {
    std::vector<IfaceIp> in;
    ifaddrs* ifa = nullptr;
    if (getifaddrs(&ifa) != 0) return {};
    for (ifaddrs* i = ifa; i; i = i->ifa_next) {
        if (!i->ifa_addr || !(i->ifa_flags & IFF_UP)) continue;
        int fam = i->ifa_addr->sa_family;
        if (fam != AF_INET && fam != AF_INET6) continue;
        in.push_back({i->ifa_name ? i->ifa_name : "", sockaddr_ip(i->ifa_addr)});
    }
    freeifaddrs(ifa);
    return pick_addrs(in, include_tailscale);
}
#endif

} // namespace fidenne
