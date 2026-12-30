// SPDX-License-Identifier: GPL-3.0-only
// Listener manager: bind/refresh of per-address sockets, accept loop, connection hand-off, stop.
#include "server.hpp"
#include "common/log.hpp"
#include "common/util.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <set>
#include <system_error>
#include "platform/files.hpp"
#include "platform/ifaces.hpp"
#ifndef _WIN32
#include <arpa/inet.h>
#include <dirent.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#include <utility>

namespace fidenne {

Server::Server(Core& core) : core_(core) {
    claimed_cache_.store(core_.claimed());
    ApprovalBook::Env aenv;
    aenv.auth = &core_.auth;
    aenv.core_id = core_.core_id;
    aenv.owner_if_first = core_.cfg.host_type != "app";
    aenv.pairing_event = [this](const json& j) { publish_event("pairing", j); };
    aenv.device_paired = [this](const std::string& device_id) {
        publish_event("devices", {{"change", "paired"}, {"device_id", device_id}});
    };
    aenv.drop_device = [this](const std::string& device_id) { revoke_device(device_id); };
    approvals_ = std::make_unique<ApprovalBook>(std::move(aenv));
}

Server::~Server() { stop(); }   // main() exits directly instead when stop() returns false

bool Server::start() {
    if (!tls_.init(core_.identity)) { log::error("tls_init_failed"); return false; }
    // Diag bundles of tickets that never reached /stream before the last stop (C-03 review L3).
    if (DIR* d = ::opendir(core_.cfg.diag_dir().c_str())) {
        while (dirent* e = ::readdir(d))
            if (std::strncmp(e->d_name, "fidenne-diag-t-", 15) == 0) fileops::unlink((core_.cfg.diag_dir() + "/" + e->d_name).c_str());
        ::closedir(d);
    }
    listener_ = std::thread([this] { listener_loop(); });
    return true;
}

bool Server::stop() {
    {
        std::lock_guard<std::mutex> g(reg_mu_);
        if (stop_.exchange(true)) return conn_threads_ == 0;
    }
    wake_.wake();
    if (listener_.joinable()) listener_.join();
    {
        std::lock_guard<std::mutex> g(reg_mu_);
        for (auto& [sid, s] : sessions_) { s->closed = true; s->conn->abort(); }
        for (auto& [id, st] : streams_) { *st.cancel = true; st.conn->abort(); }
        for (auto& [c, _] : unauth_conns_) c->abort();
    }
    // Aborted sockets end most threads at once; allow time for an encoder to
    // notice its cancel flag before giving up on a thread.
    for (int i = 0; i < 200 && conn_threads_ > 0; ++i) ::usleep(50000);
    {
        std::lock_guard<std::mutex> g(bind_mu_);
        for (auto& [ip, fd] : listeners_) close_socket(fd);
        listeners_.clear();
    }
    if (conn_threads_ > 0) { log::warn("connection_threads_left", {{"count", int64_t(conn_threads_)}}); return false; }
    return true;
}

void Server::refresh_bindings() {
    bool ts = core_.live.bind() == BindMode::LanAndTailscale;
    auto addrs = eligible_local_addrs(ts);
    std::set<std::string> dropped_ts;   // Tailscale listeners closed because the bind mode is now lan_only
    {
    std::lock_guard<std::mutex> g(bind_mu_);
    // close vanished addresses
    for (auto it = listeners_.begin(); it != listeners_.end();) {
        bool present = false;
        for (auto& a : addrs) if (a.ip == it->first) present = true;
        if (!present) {
            close_socket(it->second);
            log::info("listener_closed", {{"class", listener_class_[it->first]}});
            if (!ts && listener_class_[it->first] == "tailscale") dropped_ts.insert(it->first);
            listener_class_.erase(it->first);
            it = listeners_.erase(it);
        } else ++it;
    }
    for (auto& a : addrs) {
        if (listeners_.count(a.ip)) continue;
        bool v6 = a.ip.find(':') != std::string::npos;
#ifdef _WIN32
        Socket fd = ::socket(v6 ? AF_INET6 : AF_INET, SOCK_STREAM, 0);
        if (fd != bad_socket && !nonblocking(fd, 1)) { close_socket(fd); continue; }
#else
        Socket fd = ::socket(v6 ? AF_INET6 : AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
#endif
        if (fd == bad_socket) continue;
        int one = 1;
#ifdef _WIN32
        setsockopt(fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&one), sizeof one);
#else
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof one);
#endif
        int rc;
        if (v6) {
            setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&one), sizeof one);
            sockaddr_in6 sa{};
            sa.sin6_family = AF_INET6;
            sa.sin6_port = htons(uint16_t(core_.cfg.port));
            if (inet_pton(AF_INET6, a.ip.c_str(), &sa.sin6_addr) != 1) { close_socket(fd); continue; }
            rc = ::bind(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa);
        } else {
            sockaddr_in sa{};
            sa.sin_family = AF_INET;
            sa.sin_port = htons(uint16_t(core_.cfg.port));
            if (inet_pton(AF_INET, a.ip.c_str(), &sa.sin_addr) != 1) { close_socket(fd); continue; }
            rc = ::bind(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa);
        }
        if (rc != 0 || ::listen(fd, 16) != 0) {
#ifdef _WIN32
            const int bind_error = WSAGetLastError();
#else
            const int bind_error = errno;
#endif
            log::warn("listener_bind_failed", {{"class", std::string(addr_class_name(a.cls))}, {"errno", int64_t(bind_error)}});
            close_socket(fd);
            continue;
        }
        listeners_[a.ip] = fd;
        listener_class_[a.ip] = addr_class_name(a.cls);
        log::info("listener_bound", {{"class", std::string(addr_class_name(a.cls))}, {"port", int64_t(core_.cfg.port)}});
    }
    }
    if (dropped_ts.empty()) return;
    // lan_only also ends the connections that came in over Tailscale (C-03 review L4; self_lockout, §5.3).
    int n = 0;
    {
        std::lock_guard<std::mutex> g(reg_mu_);
        for (auto& [sid, s] : sessions_) if (dropped_ts.count(s->conn->local_ip())) { s->closed = true; s->conn->abort(); ++n; }
        for (auto& [id, st] : streams_) if (dropped_ts.count(st.conn->local_ip())) { *st.cancel = true; st.conn->abort(); ++n; }
        for (auto& [c, _] : unauth_conns_) if (dropped_ts.count(c->local_ip())) { c->abort(); ++n; }
    }
    log::info("tailscale_connections_closed", {{"count", int64_t(n)}});
}

void Server::listener_loop() {
#ifdef _WIN32
    platform::InterfaceQueryScope iface_queries;
#endif
    int64_t next_refresh = 0;
    while (!stop_) {
        int64_t now = mono_ms();
        if (rebind_.exchange(false) || now >= next_refresh) {
            refresh_bindings();
            now = mono_ms();
            next_refresh = now + int64_t(core_.cfg.iface_poll_sec) * 1000;
        }
        int64_t wait_ms = std::max<int64_t>(0, std::min<int64_t>(5000, next_refresh - now));
        if (!wake_.ok()) wait_ms = std::min<int64_t>(wait_ms, 500);
        std::vector<pollfd> pf;
        {
            std::lock_guard<std::mutex> g(bind_mu_);
            for (auto& [ip, fd] : listeners_) pf.push_back({fd, POLLIN, 0});
        }
        const bool has_wake = wake_.ok();
        if (has_wake) {
#ifdef _WIN32
            pf.push_back({Socket(wake_.native_fd()), POLLIN, 0});
#else
            pf.push_back({wake_.fd(), POLLIN, 0});
#endif
        }
        if (pf.empty()) {
            ::usleep(unsigned(std::max<int64_t>(1, wait_ms)) * 1000u);
            continue;
        }
        int r = ::poll(pf.data(), pf.size(), int(wait_ms));
        if (r <= 0) continue;
        if (has_wake && (pf.back().revents & POLLIN)) wake_.drain();
        if (stop_) break;
        const size_t n_listen = pf.size() - (has_wake ? 1u : 0u);
        for (size_t i = 0; i < n_listen; ++i) {
            auto& p = pf[i];
            if (!(p.revents & POLLIN)) continue;
#ifdef _WIN32
            Socket fd = ::accept(p.fd, nullptr, nullptr);
            if (fd != bad_socket && !nonblocking(fd, 0)) { close_socket(fd); continue; }
#else
            Socket fd = ::accept4(p.fd, nullptr, nullptr, SOCK_CLOEXEC);
#endif
            if (fd == bad_socket) continue;
            IdleReservation::Connection admission;
            {
                std::lock_guard<std::mutex> g(reg_mu_);
                admission = idle_exit_.admit_connection_locked(admission_locked());
            }
            if (admission != IdleReservation::Connection::Accepted) {
                close_socket(fd);
                if (admission == IdleReservation::Connection::Limit) log::warn("conn_rejected_unauth_limit");
                continue;
            }
            std::thread worker;
            try {
                worker = std::thread([this, fd] {
                    handle_conn(fd);
                    // Last access to Server. stop() may destroy it as soon as this reaches zero.
                    --conn_threads_;
                });
            } catch (const std::system_error&) {
                close_socket(fd);
                --unauth_;
                --conn_threads_;
                log::warn("conn_worker_unavailable");
                continue;
            }
            worker.detach();
        }
    }
}

// First-byte sniff (PROTOCOL.md 8.2): 0x16 is a TLS record and goes to the TLS path unchanged; anything
// else is the status page when it is enabled, and is closed without a byte when it is not.
void Server::handle_conn(Socket fd) {
    bool counted = true;
    auto release = [&] { if (counted) { --unauth_; counted = false; } };
    // One absolute deadline from accept covers the first-byte wait, the HTTP head and the TLS handshake.
    const int64_t deadline = mono_ms() + kHttpHeadTimeoutMs;
    {
        uint8_t first = 0;
        bool got = false;
        while (!got) {
            int64_t left = deadline - mono_ms();
            if (left <= 0 || stop_) break;
            pollfd pf{fd, POLLIN, 0};
            int r = ::poll(&pf, 1, int(left > 200 ? 200 : left));   // short slices so stop() is noticed
            if (r < 0 && errno == EINTR) continue;
            if (r == 0) continue;
            if (r < 0) break;
            auto k = socket_recv(fd, &first, 1, MSG_PEEK);
            if (k < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            if (k <= 0) break;
            got = true;
        }
        if (!got) { close_socket(fd); release(); return; }
        if (first != 0x16) {
            if (status_enabled()) handle_status_conn(fd, deadline);
            else close_socket(fd);
            release();
            return;
        }
    }
    std::unique_ptr<TlsConn> c = tls_.accept(fd, int(std::max<int64_t>(1, deadline - mono_ms())));
    if (!c) { release(); return; }
    {
        std::lock_guard<std::mutex> g(reg_mu_);
        unauth_conns_[c.get()] = true;
    }
    auto unregister = [&] { std::lock_guard<std::mutex> g(reg_mu_); unauth_conns_.erase(c.get()); };
    c->set_timeouts(10000, 30000);
    std::string path, proto;
    if (!WsConn::server_handshake(*c, path, proto)) { unregister(); release(); return; }
    unregister();
    if (path == "/control") control_session(std::move(c), release);
    else media_session(std::move(c), release);
    release();
}

void Server::handle_status_conn(Socket fd, int64_t deadline_ms) {
    sockaddr_storage ss{};
    socklen_t l = sizeof ss;
    std::string ip = getpeername(fd, reinterpret_cast<sockaddr*>(&ss), &l) == 0 ? sockaddr_ip(&ss) : std::string("?");
    if (!status_rl_.enter(ip)) { close_socket(fd); return; }   // more than 2 at once from one address: no reply
    struct Leave { StatusRateLimiter& r; const std::string& ip; ~Leave() { r.leave(ip); } } leave{status_rl_, ip};
    FdDeadlineStream s(fd, deadline_ms, &stop_);
    if (!status_rl_.allow(ip, mono_ms())) {
        std::string r = http_status_error(429);
        s.write_all(r.data(), r.size());
    } else {
        serve_http_status(s, s, [this] { return status_doc(); });
    }
    ::shutdown(fd, SHUT_WR);
    {   // Discard what the client still sends (briefly, bounded) so close() does not RST the reply away.
        FdDeadlineStream drain(fd, mono_ms() + 300);
        char junk[1024];
        for (int i = 0; i < 16 && drain.read(junk, sizeof junk) > 0; ++i) {}
    }
    close_socket(fd);
}

// Builds only what PROTOCOL.md 8.2 lists: counts and state, never paths, names, addresses or ids.
StatusDoc Server::status_doc() {
    return status_cache_.get(mono_ms(), [this] { return build_status_doc(); });
}

StatusDoc Server::build_status_doc() {
    StatusDoc d;
    { std::lock_guard<std::mutex> g(status_mu_); d.name = status_opts_.name; }
    d.version = kVersion;
    d.uptime_sec = (now_unix_ms() - core_.health.started_ms) / 1000;
    json h = core_.library->health_summary();
    d.folders_online = h.value("roots_online", int64_t(0));
    int64_t unreadable = h.value("roots_unreadable", int64_t(0));
    d.folders_offline = h.value("roots_offline", int64_t(0));   // v1 meaning: every root not online (unreadable included)
    d.tracks = h["tracks"].value("online", int64_t(0));
    if (d.folders_offline - unreadable > 0) d.problems.push_back("root_offline");
    if (unreadable > 0) d.problems.push_back("root_unreadable");
    if (core_.health.disk_warning) d.problems.push_back("disk_low");
    bool no_listener;
    { std::lock_guard<std::mutex> g(bind_mu_); no_listener = listeners_.empty(); }
    if (no_listener) d.problems.push_back("no_listener");
    bool unclaimed = !core_.claimed();
    if (!d.problems.empty()) d.state = "problem";
    else if (unclaimed) d.state = "unclaimed";
    else if (core_.scanner->scanning()) d.state = "scanning";   // the scanner exposes no percentage: scan_percent stays null
    else d.state = "ready";
    return d;
}

} // namespace fidenne
