// SPDX-License-Identifier: Apache-2.0
#include "net/http_status.hpp"
#include "common/util.hpp"
#include "json.hpp"

#include <cerrno>
#include <iterator>
#ifndef _WIN32
#include <poll.h>
#include <sys/socket.h>
#endif

namespace fidenne {

namespace {

const char* reason(int s) {
    switch (s) {
        case 200: return "OK";
        case 400: return "Bad Request";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 429: return "Too Many Requests";
        default: return "Error";
    }
}

std::string response(int status, const std::string& type, const std::string& body, bool head_only, const std::string& extra = "") {
    std::string r = "HTTP/1.1 " + std::to_string(status) + " " + reason(status) + "\r\n";
    r += "Content-Type: " + type + "\r\n";
    r += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    r += extra;
    r += "Connection: close\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n"
         "Content-Security-Policy: default-src 'none'; style-src 'unsafe-inline'\r\n\r\n";
    if (!head_only) r += body;
    return r;
}

bool is_tchar(unsigned char c) {
    if (c >= '0' && c <= '9') return true;
    if (c >= 'A' && c <= 'Z') return true;
    if (c >= 'a' && c <= 'z') return true;
    return c && std::string("!#$%&'*+-.^_`|~").find(char(c)) != std::string::npos;
}

std::string html_escape(const std::string& s) {
    std::string o;
    for (char c : s) {
        switch (c) {
            case '&': o += "&amp;"; break;
            case '<': o += "&lt;"; break;
            case '>': o += "&gt;"; break;
            case '"': o += "&quot;"; break;
            case '\'': o += "&#39;"; break;
            default: o += c;
        }
    }
    return o;
}

// The state strings are the contract's; anything else collapses so a bug cannot leak text.
bool known_state(const std::string& s) { return s == "unclaimed" || s == "ready" || s == "scanning" || s == "problem"; }

} // namespace

std::string status_json_text(const StatusDoc& d) {
    nlohmann::json j;
    j["service"] = "fidenne-core";
    j["name"] = d.name;
    j["version"] = d.version;
    j["state"] = known_state(d.state) ? d.state : "problem";
    if (d.scan_percent >= 0) j["scan_percent"] = d.scan_percent > 100 ? 100 : d.scan_percent;
    else j["scan_percent"] = nullptr;
    j["tracks"] = d.tracks;
    j["folders_online"] = d.folders_online;
    j["folders_offline"] = d.folders_offline;
    j["uptime_sec"] = d.uptime_sec;
    j["problems"] = d.problems;
    return j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

std::string status_html_text(const StatusDoc& d) {
    std::string state;
    if (d.state == "unclaimed") state = "setting up (not paired yet)";
    else if (d.state == "scanning") state = "scanning" + (d.scan_percent >= 0 ? " " + std::to_string(d.scan_percent) + " %" : std::string());
    else if (d.state == "ready") state = "ready";
    else state = "problem";
    std::string h = "<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
                    "<title>" + html_escape(d.name) + "</title><style>body{font:16px system-ui,sans-serif;max-width:32rem;margin:2rem auto;padding:0 1rem}"
                    "dt{color:#666;margin-top:.6rem}dd{margin:0}</style></head><body><h1>" + html_escape(d.name) + "</h1><dl>";
    h += "<dt>State</dt><dd>" + html_escape(state) + "</dd>";
    h += "<dt>Version</dt><dd>" + html_escape(d.version) + "</dd>";
    h += "<dt>Tracks</dt><dd>" + std::to_string(d.tracks) + "</dd>";
    h += "<dt>Folders</dt><dd>" + std::to_string(d.folders_online) + " online, " + std::to_string(d.folders_offline) + " offline</dd>";
    h += "<dt>Uptime</dt><dd>" + std::to_string(d.uptime_sec / 3600) + " h " + std::to_string(d.uptime_sec / 60 % 60) + " min</dd>";
    if (!d.problems.empty()) {
        h += "<dt>Problems</dt><dd>";
        for (size_t i = 0; i < d.problems.size(); ++i) h += (i ? ", " : "") + html_escape(d.problems[i]);
        h += "</dd>";
    }
    h += "</dl><p>Open the FIDENNE app and choose Add Core.</p>";
    if (d.state == "unclaimed") h += "<p>The pairing code is in your NAS's container log.</p>";
    h += "</body></html>";
    return h;
}

std::string http_status_error(int status, bool head_only) {
    std::string body = std::string(reason(status)) + "\n";
    return response(status, "text/plain; charset=utf-8", body, head_only, status == 405 ? "Allow: GET, HEAD\r\n" : "");
}

std::string http_status_reply(const std::string& head, const StatusProvider& provider, int* status_out) {
    int dummy = 0;
    int& st = status_out ? *status_out : dummy;
    bool head_req = false;   // set once the method is known: HEAD never gets a body, errors included
    auto fail = [&](int s) { st = s; return http_status_error(s, head_req); };

    if (head.size() > kHttpHeadMax || head.size() < 4 || head.compare(head.size() - 4, 4, "\r\n\r\n") != 0) return fail(400);
    // Only printable ASCII, TAB, and CRLF pairs: no NUL, no bare CR or LF, no 8-bit bytes.
    for (size_t i = 0; i < head.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(head[i]);
        if (c == '\r') { if (i + 1 >= head.size() || head[i + 1] != '\n') return fail(400); }
        else if (c == '\n') { if (i == 0 || head[i - 1] != '\r') return fail(400); }
        else if (c != '\t' && (c < 0x20 || c > 0x7e)) return fail(400);
    }
    size_t eol = head.find("\r\n");
    std::string line = head.substr(0, eol);
    // Header lines: "name: value", no folding.
    for (size_t pos = eol + 2; pos + 2 < head.size();) {
        size_t e = head.find("\r\n", pos);
        std::string h = head.substr(pos, e - pos);
        pos = e + 2;
        size_t colon = h.find(':');
        if (colon == 0 || colon == std::string::npos) return fail(400);
        for (size_t i = 0; i < colon; ++i) if (!is_tchar(static_cast<unsigned char>(h[i]))) return fail(400);
    }
    // Request line: METHOD SP target SP HTTP/1.0|1.1 with single spaces.
    size_t s1 = line.find(' ');
    size_t s2 = s1 == std::string::npos ? s1 : line.find(' ', s1 + 1);
    if (s2 == std::string::npos || line.find(' ', s2 + 1) != std::string::npos) return fail(400);
    std::string method = line.substr(0, s1), target = line.substr(s1 + 1, s2 - s1 - 1), ver = line.substr(s2 + 1);
    if (method.empty() || target.empty() || (ver != "HTTP/1.1" && ver != "HTTP/1.0")) return fail(400);
    for (char c : method) if (!is_tchar(static_cast<unsigned char>(c))) return fail(400);
    head_req = method == "HEAD";
    if (method != "GET" && method != "HEAD") return fail(405);
    if (target[0] != '/') return fail(400);
    std::string path = target.substr(0, target.find_first_of("?#"));
    bool head_only = method == "HEAD";
    if (path == "/status.json") {
        st = 200;
        return response(200, "application/json", status_json_text(provider()), head_only);
    }
    if (path == "/") {
        st = 200;
        return response(200, "text/html; charset=utf-8", status_html_text(provider()), head_only);
    }
    return fail(404);
}

int serve_http_status(ByteStream& in, ByteStream& out, const StatusProvider& provider) {
    std::string head;
    bool complete = false;
    while (!complete && head.size() <= kHttpHeadMax) {
        char buf[512];
        size_t want = kHttpHeadMax + 1 - head.size();
        int n = in.read(buf, want < sizeof buf ? want : sizeof buf);
        if (n <= 0) break;
        head.append(buf, size_t(n));
        size_t end = head.find("\r\n\r\n");
        if (end != std::string::npos) { head.resize(end + 4); complete = true; }
    }
    int status = 400;
    std::string r = complete ? http_status_reply(head, provider, &status) : http_status_error(400);
    out.write_all(r.data(), r.size());
    return status;
}

StatusDoc StatusDocCache::get(int64_t now_ms, const std::function<StatusDoc()>& build) {
    std::lock_guard<std::mutex> g(mu_);
    if (!have_ || now_ms - built_ms_ >= ttl_ms_ || now_ms < built_ms_) {
        doc_ = build();
        built_ms_ = now_ms;
        have_ = true;
    }
    return doc_;
}

bool StatusRateLimiter::allow(const std::string& ip, int64_t now_ms) {
    std::lock_guard<std::mutex> g(mu_);
    if (buckets_.size() > 512) {   // bounded memory: drop buckets idle for over 10 s
        for (auto it = buckets_.begin(); it != buckets_.end();) it = now_ms - it->second.last_ms > 10000 ? buckets_.erase(it) : std::next(it);
        if (buckets_.size() > 512) return false;
    }
    auto it = buckets_.find(ip);
    if (it == buckets_.end()) {
        Bucket b;
        b.last_ms = now_ms;
        b.tokens = kHttpPerAddressPerSec - 1;
        buckets_[ip] = b;
        return true;
    }
    Bucket& b = it->second;
    double add = double(now_ms - b.last_ms) * kHttpPerAddressPerSec / 1000.0;
    b.tokens = b.tokens + add > kHttpPerAddressPerSec ? double(kHttpPerAddressPerSec) : b.tokens + add;
    b.last_ms = now_ms;
    if (b.tokens < 1) return false;
    b.tokens -= 1;
    return true;
}

bool StatusRateLimiter::enter(const std::string& ip) {
    std::lock_guard<std::mutex> g(mu_);
    int& n = open_[ip];
    if (n >= kHttpPerAddressConcurrent) return false;
    ++n;
    return true;
}

void StatusRateLimiter::leave(const std::string& ip) {
    std::lock_guard<std::mutex> g(mu_);
    auto it = open_.find(ip);
    if (it != open_.end() && --it->second <= 0) open_.erase(it);
}

int FdDeadlineStream::read(void* p, size_t n) {
    for (;;) {
        int64_t left = deadline_ - mono_ms();
        if (left <= 0) { errno = ETIMEDOUT; return -1; }
        if (stop_ && stop_->load()) { errno = ECANCELED; return -1; }
        pollfd pf{fd_, POLLIN, 0, };
        int r = ::poll(&pf, 1, int(stop_ && left > 200 ? 200 : left));
        if (r < 0 && errno == EINTR) continue;
        if (r == 0 && stop_) continue;   // slice elapsed; the deadline check at the top decides
        if (r <= 0) { if (r == 0) errno = ETIMEDOUT; return -1; }
        auto k = socket_recv(fd_, p, n, 0);
        if (k < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        return int(k);
    }
}

bool FdDeadlineStream::write_all(const void* p, size_t n) {
    const char* c = static_cast<const char*>(p);
    // Writes get their own 2 s budget: the read deadline may already have passed (that is why we answer 400).
    int64_t wdeadline = mono_ms() + 2000;
    while (n) {
        int64_t left = wdeadline - mono_ms();
        if (left <= 0) return false;
        pollfd pf{fd_, POLLOUT, 0, };
        int r = ::poll(&pf, 1, int(left));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        auto k = socket_send(fd_, c, n, MSG_NOSIGNAL);
        if (k < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (k <= 0) return false;
        c += k;
        n -= size_t(k);
    }
    return true;
}

} // namespace fidenne
