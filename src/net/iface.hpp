// SPDX-License-Identifier: Apache-2.0
// Address policy (FR-AUTH-02/05): only private LAN and Tailscale addresses are
// ever bound, never a wildcard; pairing only from private LAN peers.
#pragma once
#include <string>
#include <vector>

namespace fidenne {

enum class AddrClass { Lan, Tailscale, Loopback, Other };

AddrClass classify_ip(const std::string& ip);
const char* addr_class_name(AddrClass c);

struct LocalAddr { std::string ip; std::string ifname; AddrClass cls; };
struct IfaceIp { std::string ifname; std::string ip; };

// true: the interface belongs to Tailscale. Linux and macOS: name starts with "tailscale" (Linux), or "utun" and the address set holds an fd7a:115c:a1e0::/48 address. Windows: adapter name starts with "Tailscale".
bool is_tailscale_iface(const std::string& name, const std::vector<std::string>& ips_of_iface);

// Local addresses eligible for binding from one interface listing (pure).
std::vector<LocalAddr> pick_addrs(const std::vector<IfaceIp>& in, bool include_tailscale);

// Local addresses eligible for binding. include_tailscale=false for lan_only mode.
std::vector<LocalAddr> eligible_local_addrs(bool include_tailscale);

} // namespace fidenne
