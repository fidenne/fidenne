// SPDX-License-Identifier: Apache-2.0
// Read-only LAN status page (PROTOCOL.md 8.2): a tiny HTTP/1.x handler reached when the first byte of a
// connection is not a TLS record. Pure parsing/rendering lives here so it can be unit-tested and fuzzed
// without sockets; listener.cpp only does the first-byte sniff and the socket plumbing.
#pragma once
#include "net/socket.hpp"
#include "net/stream.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace fidenne {

constexpr size_t kHttpHeadMax = 4096;        // request line + headers + blank line
constexpr int kHttpHeadTimeoutMs = 5000;
constexpr int kHttpPerAddressPerSec = 5;
constexpr int kHttpPerAddressConcurrent = 2;   // PROTOCOL.md 8.2: over this the connection is closed without a reply

struct StatusPageOptions {
    bool enabled = false;                    // off: the socket answers TLS only
    std::string name = "FIDENNE Core";       // shown on the page; user text, HTML-escaped
};

// Everything the page may show. Nothing else is ever added (no paths, folder names, device names,
// titles, addresses, core_id, pairing code).
struct StatusDoc {
    std::string name;
    std::string version;
    std::string state;                       // unclaimed | ready | scanning | problem
    int scan_percent = -1;                   // -1 -> JSON null
    int64_t tracks = 0;
    int64_t folders_online = 0, folders_offline = 0;
    int64_t uptime_sec = 0;
    std::vector<std::string> problems;       // PROTOCOL.md 5.4 warning names
};

std::string status_json_text(const StatusDoc& d);
std::string status_html_text(const StatusDoc& d);

using StatusProvider = std::function<StatusDoc()>;

// Reads one request head from `in` and writes exactly one response to `out`. Returns the status code sent.
// A head not finished within kHttpHeadMax bytes, or when `in` ends or times out first, answers 400.
// The request body is never read.
int serve_http_status(ByteStream& in, ByteStream& out, const StatusProvider& provider);

// Pure part, exposed for tests: `head` is a complete head (ends with CRLF CRLF).
std::string http_status_reply(const std::string& head, const StatusProvider& provider, int* status_out = nullptr);
std::string http_status_error(int status, bool head_only = false);

// Per-address limiter: at most kHttpPerAddressPerSec requests per second (token bucket, bounded map).
class StatusRateLimiter {
public:
    bool allow(const std::string& ip, int64_t now_ms);
    // Concurrent HTTP connections per address; enter() false = close silently, leave() when done.
    bool enter(const std::string& ip);
    void leave(const std::string& ip);
private:
    std::map<std::string, int> open_;
    struct Bucket { double tokens = kHttpPerAddressPerSec; int64_t last_ms = 0; };
    std::mutex mu_;
    std::map<std::string, Bucket> buckets_;
};

// Short-lived cache of the assembled document: the builder (library counts under the library mutex) runs
// at most once per window however fast requests arrive. The lock is held while building, so concurrent
// requests wait for that one build instead of starting their own.
class StatusDocCache {
public:
    explicit StatusDocCache(int64_t ttl_ms = 1500) : ttl_ms_(ttl_ms) {}
    StatusDoc get(int64_t now_ms, const std::function<StatusDoc()>& build);
private:
    std::mutex mu_;
    int64_t ttl_ms_;
    int64_t built_ms_ = 0;
    bool have_ = false;
    StatusDoc doc_;
};

// ByteStream over a plain socket with an absolute deadline (mono_ms), used by the listener.
class FdDeadlineStream : public ByteStream {
public:
    // `stop`: when it becomes true a blocked read fails within ~200 ms (server shutdown).
    FdDeadlineStream(Socket fd, int64_t deadline_ms, const std::atomic<bool>* stop = nullptr) : fd_(fd), deadline_(deadline_ms), stop_(stop) {}
    int read(void* p, size_t n) override;
    bool write_all(const void* p, size_t n) override;
private:
    Socket fd_;
    int64_t deadline_;
    const std::atomic<bool>* stop_;
};

} // namespace fidenne
