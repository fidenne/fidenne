// SPDX-License-Identifier: GPL-3.0-only
// Claim window and source keys (PROTOCOL.md §7.1). C-05.
#include "claim.hpp"
#include "common/util.hpp"

#include <algorithm>
#include <openssl/crypto.h>
#include <utility>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif

namespace fidenne {

namespace {

void wipe_code(std::string& s) {
    if (!s.empty()) {
        OPENSSL_cleanse(s.data(), s.size());
        s.clear();
    }
}

int lock_sec(int locks) {
    int sec = 60;
    for (int i = 1; i < locks && sec < 900; ++i) sec = std::min(900, sec * 2);
    return sec;
}

} // namespace

ClaimWindow::~ClaimWindow() { wipe_code(code_); }

void ClaimWindow::open(int64_t now, std::string code, bool from_file) {
    wipe_code(code_);
    code_ = std::move(code);
    from_file_ = from_file;
    opened_ms_ = now;
    total_fails_ = 0;
    sources_.clear();
    open_ = true;
}

void ClaimWindow::close() {
    wipe_code(code_);
    sources_.clear();
    total_fails_ = 0;
    opened_ms_ = 0;
    from_file_ = false;
    open_ = false;
}

bool ClaimWindow::is_open(int64_t now) const {
    return open_ && now < opened_ms_ + int64_t(kTtlSec) * 1000;
}

bool ClaimWindow::from_file() const { return open_ && from_file_; }

int ClaimWindow::expires_in_sec(int64_t now) const {
    if (!is_open(now)) return 0;
    const int64_t ttl = int64_t(kTtlSec) * 1000;
    int64_t rem = opened_ms_ + ttl - now;
    if (rem > ttl) rem = ttl;
    if (rem <= 0) return 0;
    return int((rem + 999) / 1000);
}

const std::string& ClaimWindow::code() const { return code_; }

int ClaimWindow::locked_for_sec(const std::string& source, int64_t now) const {
    if (!is_open(now)) return 0;
    auto it = sources_.find(source);
    if (it == sources_.end() || it->second.locked_until <= now) return 0;
    int64_t rem = it->second.locked_until - now;
    int64_t sec = (rem + 999) / 1000;
    if (sec < 1) sec = 1;
    if (sec > 900) sec = 900;
    return int(sec);
}

int ClaimWindow::miss(const std::string& source, int64_t now) {
    if (!is_open(now)) return 0;
    if (++total_fails_ >= kFailCap) {
        close();
        return 0;
    }
    Source& s = sources_[source];
    if (++s.fails < 3) return 0;
    s.fails = 0;
    ++s.locks;
    int sec = lock_sec(s.locks);
    s.locked_until = now + int64_t(sec) * 1000;
    return sec;
}

std::string source_key(const std::string& ip) {
    uint8_t buf[16];
    if (::inet_pton(AF_INET, ip.c_str(), buf) == 1) return "v4:" + to_hex(buf, 4);
    if (::inet_pton(AF_INET6, ip.c_str(), buf) == 1) {
        static const uint8_t mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
        if (std::equal(mapped, mapped + 12, buf)) return "v4:" + to_hex(buf + 12, 4);
        return "v6:" + to_hex(buf, 8);
    }
    return "";
}

} // namespace fidenne
