// SPDX-License-Identifier: GPL-3.0-only
#include "core/host_checks.hpp"

#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <sstream>

#ifdef __linux__
#include <sys/statvfs.h>
#endif

namespace fidenne {

namespace {

bool read_text(const std::string& path, std::string& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    if (f.bad()) return false;
    out = ss.str();
    return true;
}

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

bool parse_ll(const std::string& s, long long& v) {
    std::string t = trim(s);
    if (t.empty()) return false;
    errno = 0;
    char* end = nullptr;
    long long x = std::strtoll(t.c_str(), &end, 10);
    if (errno != 0 || !end || *end != '\0') return false;
    v = x;
    return true;
}

// IPv4 in 172.16.0.0/12. Accepts the usual dotted decimal form (and the
// ::ffff: form of a mapped address); anything else is not in the range.
bool in_172_16(const std::string& ip) {
    std::string s = ip;
    const char* mapped = "::ffff:";
    if (s.size() > 7 && s.compare(0, 7, mapped) == 0) s = s.substr(7);
    unsigned oct[4] = {0, 0, 0, 0};
    size_t pos = 0;
    for (int i = 0; i < 4; ++i) {
        if (pos >= s.size()) return false;
        size_t start = pos;
        unsigned v = 0;
        while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') {
            v = v * 10 + unsigned(s[pos] - '0');
            if (++pos - start > 3 || v > 255) return false;
        }
        if (pos == start) return false;
        oct[i] = v;
        if (i < 3) {
            if (pos >= s.size() || s[pos] != '.') return false;
            ++pos;
        }
    }
    if (pos != s.size()) return false;
    return oct[0] == 172 && oct[1] >= 16 && oct[1] <= 31;
}

bool eth_name(const std::string& name) {
    if (name.size() <= 3 || name.compare(0, 3, "eth") != 0) return false;
    for (size_t i = 3; i < name.size(); ++i)
        if (name[i] < '0' || name[i] > '9') return false;
    return true;
}

bool bridge_network(const HostCheckEnv& e) {
    if (e.addrs.empty()) return false;
    for (const LocalAddr& a : e.addrs) {
        if (!in_172_16(a.ip) || !eth_name(a.ifname)) return false;
        std::string idx_s, link_s;
        if (!read_text(e.sys_net + "/" + a.ifname + "/ifindex", idx_s)) return false;
        if (!read_text(e.sys_net + "/" + a.ifname + "/iflink", link_s)) return false;
        long long idx = 0, link = 0;
        if (!parse_ll(idx_s, idx) || !parse_ll(link_s, link)) return false;
        if (link == idx) return false;
    }
    return true;
}

// mountinfo escapes space, tab, newline and backslash as \NNN octal.
std::string unescape_mountinfo(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 3 < s.size() && s[i + 1] >= '0' && s[i + 1] <= '7' &&
            s[i + 2] >= '0' && s[i + 2] <= '7' && s[i + 3] >= '0' && s[i + 3] <= '7') {
            int v = (s[i + 1] - '0') * 64 + (s[i + 2] - '0') * 8 + (s[i + 3] - '0');
            out.push_back(static_cast<char>(v));
            i += 3;
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

std::string norm_dir(std::string p) {
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    return p;
}

bool is_config_or_above(const std::string& mount_point, const std::string& config_dir) {
    std::string mp = norm_dir(unescape_mountinfo(mount_point));
    std::string cfg = norm_dir(config_dir);
    if (mp.empty() || mp == "/" || cfg.empty()) return false;
    if (mp == cfg) return true;
    return mp.size() < cfg.size() && cfg.compare(0, mp.size(), mp) == 0 && cfg[mp.size()] == '/';
}

bool config_not_persistent(const HostCheckEnv& e) {
    if (e.config_dir.empty()) return false;
    std::string text;
    if (!read_text(e.mountinfo, text) || text.empty()) return false;
    bool any_line = false;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (trim(line).empty()) continue;
        any_line = true;
        // id parent major:minor root mountpoint options ...; the mount point is the fifth field.
        std::istringstream ls(line);
        std::string field;
        for (int i = 0; i < 5; ++i) {
            if (!(ls >> field)) { field.clear(); break; }
        }
        if (!field.empty() && is_config_or_above(field, e.config_dir)) return false;
    }
    return any_line;
}

enum class RoState { Unknown, ReadOnly, Writable };

RoState root_ro(const HostCheckEnv& e, const std::string& root) {
    if (e.is_ro) return e.is_ro(root) ? RoState::ReadOnly : RoState::Writable;
#ifdef __linux__
    struct statvfs s{};
    if (::statvfs(root.c_str(), &s) != 0) return RoState::Unknown;
    return (s.f_flag & ST_RDONLY) ? RoState::ReadOnly : RoState::Writable;
#else
    (void)e;
    (void)root;
    return RoState::Unknown;
#endif
}

bool music_mount_writable(const HostCheckEnv& e) {
    for (const std::string& r : e.roots) {
        if (r.empty()) continue;
        if (root_ro(e, r) == RoState::Writable) return true;
    }
    return false;
}

} // namespace

std::vector<std::string> host_warnings(const HostCheckEnv& e) {
    std::vector<std::string> out;
    if (bridge_network(e)) out.push_back("bridge_network");
    if (config_not_persistent(e)) out.push_back("config_not_persistent");
    if (music_mount_writable(e)) out.push_back("music_mount_writable");
    return out;
}

} // namespace fidenne
