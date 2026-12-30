// SPDX-License-Identifier: GPL-3.0-only
// Claim window (PROTOCOL.md §7.1): window lifetime and per-source lockout. C-05.
#pragma once
#include <cstdint>
#include <map>
#include <string>

namespace fidenne {

// PROTOCOL.md 7.1. Not thread safe: Server uses it with pair_mu_ held. `now` = mono_ms() of the caller.
class ClaimWindow {
public:
    static constexpr int kTtlSec = 1800, kFailCap = 10000;
    ClaimWindow() = default;
    ~ClaimWindow();
    void open(int64_t now, std::string code, bool from_file);   // new code; counters and locks start again
    void close();                                               // code gone, counters gone
    bool is_open(int64_t now) const;
    bool from_file() const;
    int expires_in_sec(int64_t now) const;                      // rounded up, 1..1800; 0 when closed
    const std::string& code() const;
    int locked_for_sec(const std::string& source, int64_t now) const;   // rounded up, 0 = not locked
    // A wrong proof of a source that is not locked. Returns the seconds it is locked for now, 0 = not yet. At kFailCap the window closes.
    int miss(const std::string& source, int64_t now);

private:
    struct Source {
        int fails = 0;
        int locks = 0;
        int64_t locked_until = 0;   // mono_ms
    };
    bool open_ = false;
    bool from_file_ = false;
    int64_t opened_ms_ = 0;
    std::string code_;
    int total_fails_ = 0;
    std::map<std::string, Source> sources_;
};

// v4:c0000207 or v6:20010db800010002 (pairing_vectors.json source_keys); IPv4-mapped IPv6 counts as IPv4. "" when it is no address.
std::string source_key(const std::string& ip);

} // namespace fidenne
