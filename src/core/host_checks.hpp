// SPDX-License-Identifier: GPL-3.0-only
// Host self-checks for the Docker container (C-10, PROTOCOL.md §5.4):
// bridge networking, a config folder that is not a volume, and a writable
// music mount. The inputs are passed in so tests can use stored trees.
#pragma once
#include "net/iface.hpp"

#include <functional>
#include <string>
#include <vector>

namespace fidenne {

struct HostCheckEnv {
    std::string mountinfo = "/proc/self/mountinfo";
    std::string sys_net = "/sys/class/net";
    std::string config_dir;
    std::vector<std::string> roots;
    std::vector<LocalAddr> addrs;
    std::function<bool(const std::string&)> is_ro;  // optional test override for statvfs ST_RDONLY
};

// Warning names in PROTOCOL.md §5.4 order: bridge_network, config_not_persistent,
// music_mount_writable. Unreadable inputs are skipped, never guessed.
std::vector<std::string> host_warnings(const HostCheckEnv& e);

} // namespace fidenne
