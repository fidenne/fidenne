// SPDX-License-Identifier: Apache-2.0
// POSIX interface listing (getifaddrs). No network category exists here.
#if !defined(_WIN32)

#include "platform/ifaces.hpp"

#include <arpa/inet.h>
#include <cstdlib>
#include <cstring>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>

namespace fidenne::platform {

namespace {
int mask_bits(const sockaddr* m) {
    if (!m) return 0;
    const uint8_t* b = nullptr;
    size_t n = 0;
    if (m->sa_family == AF_INET) { b = reinterpret_cast<const uint8_t*>(&reinterpret_cast<const sockaddr_in*>(m)->sin_addr); n = 4; }
    else if (m->sa_family == AF_INET6) { b = reinterpret_cast<const sockaddr_in6*>(m)->sin6_addr.s6_addr; n = 16; }
    int bits = 0;
    for (size_t i = 0; i < n; ++i)
        for (int k = 7; k >= 0; --k) {
            if (!(b[i] >> k & 1)) return bits;
            ++bits;
        }
    return bits;
}
} // namespace

std::vector<IfaceAddr> list_iface_addrs(std::string* err) {
    std::vector<IfaceAddr> out;
    ifaddrs* ifa = nullptr;
    if (getifaddrs(&ifa) != 0) { if (err) *err = "getifaddrs"; return out; }
    for (ifaddrs* i = ifa; i; i = i->ifa_next) {
        if (!i->ifa_addr) continue;
        int fam = i->ifa_addr->sa_family;
        if (fam != AF_INET && fam != AF_INET6) continue;
        char ip[INET6_ADDRSTRLEN] = {0};
        if (fam == AF_INET) inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(i->ifa_addr)->sin_addr, ip, sizeof ip);
        else inet_ntop(AF_INET6, &reinterpret_cast<sockaddr_in6*>(i->ifa_addr)->sin6_addr, ip, sizeof ip);
        IfaceAddr a;
        a.name = a.id = i->ifa_name ? i->ifa_name : "";
        a.index = i->ifa_name ? if_nametoindex(i->ifa_name) : 0;
        a.up = (i->ifa_flags & IFF_UP) != 0;
        a.multicast = (i->ifa_flags & IFF_MULTICAST) != 0;
        a.loopback = (i->ifa_flags & IFF_LOOPBACK) != 0;
        a.tunnel = (i->ifa_flags & IFF_POINTOPOINT) != 0;
        a.ip = ip;
        a.prefix = mask_bits(i->ifa_netmask);
        a.v6 = fam == AF_INET6;
        a.category = NetCategory::NotApplicable;
        out.push_back(std::move(a));
    }
    freeifaddrs(ifa);
    return out;
}

bool test_ts_iface_hook(const std::string& name) {
#ifdef FIDENNE_TEST_HOOKS
    const char* v = std::getenv("FIDENNE_TEST_TS_IFACE");
    return v && *v && name == v;
#else
    (void)name;
    return false;
#endif
}

} // namespace fidenne::platform

#endif
