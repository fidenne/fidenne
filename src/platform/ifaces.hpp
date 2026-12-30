// SPDX-License-Identifier: Apache-2.0
// Local interface addresses with the OS network category (C-08).
//
// PLAN §2b / §6.1: on Windows the Core binds and advertises only on adapters
// whose network is categorised Private or Domain (Network List Manager).
// Public networks (a café Wi-Fi) and adapters without a categorised network
// (Unknown: "Identifying...", the WSL / Hyper-V vEthernet switches, a
// disconnected adapter) are never used. POSIX has no such category
// (NotApplicable) and the address-class rules of net/iface.cpp apply alone.
#pragma once
#include <memory>
#include <string>
#include <vector>

namespace fidenne::platform {

enum class NetCategory { NotApplicable, Unknown, Public, Private, Domain };

inline const char* net_category_name(NetCategory c) {
    switch (c) {
        case NetCategory::NotApplicable: return "n/a";
        case NetCategory::Public: return "public";
        case NetCategory::Private: return "private";
        case NetCategory::Domain: return "domain";
        default: return "unknown";
    }
}
// Private / Domain / NotApplicable -> true; Public / Unknown -> false.
inline bool category_allows_serving(NetCategory c) {
    return c == NetCategory::Private || c == NetCategory::Domain || c == NetCategory::NotApplicable;
}

struct IfaceAddr {
    std::string name;        // POSIX: interface name; Windows: adapter friendly name (UTF-8)
    std::string id;          // POSIX: same as name; Windows: adapter GUID "{...}"
    unsigned index = 0;      // interface index (Windows: IfIndex, else Ipv6IfIndex)
    bool up = false;
    bool multicast = false;
    bool loopback = false;
    bool tunnel = false;     // Windows IF_TYPE_TUNNEL / PPP; POSIX IFF_POINTOPOINT
    std::string ip;          // numeric, no scope suffix
    int prefix = 0;
    bool v6 = false;
    NetCategory category = NetCategory::NotApplicable;
};

#if defined(_WIN32)
// Place on the polling thread's stack. Queries outside a scope are one-shot.
class InterfaceQueryScope {
public:
    InterfaceQueryScope();
    ~InterfaceQueryScope();
    InterfaceQueryScope(const InterfaceQueryScope&) = delete;
    InterfaceQueryScope& operator=(const InterfaceQueryScope&) = delete;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
#endif

// Every unicast address of every interface; *err is set when the listing (or,
// on Windows, the category query) failed. A failed category query leaves
// Unknown, which never serves (fail closed).
std::vector<IfaceAddr> list_iface_addrs(std::string* err = nullptr);

// Test hook compiled only with FIDENNE_TEST_HOOKS: FIDENNE_TEST_TS_IFACE names the interface to treat as Tailscale.
bool test_ts_iface_hook(const std::string& name);

// Only addresses that are up and whose category allows serving.
inline std::vector<IfaceAddr> serving_iface_addrs(std::string* err = nullptr) {
    std::vector<IfaceAddr> out;
    for (auto& a : list_iface_addrs(err))
        if (a.up && category_allows_serving(a.category)) out.push_back(a);
    return out;
}

} // namespace fidenne::platform
