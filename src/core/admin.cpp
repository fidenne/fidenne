// SPDX-License-Identifier: GPL-3.0-only
#include "admin.hpp"
#include "admin_rpc.hpp"
#include "diag.hpp"
#include "server.hpp"
#include "common/log.hpp"
#include "common/util.hpp"
#include "platform/files.hpp"

#include <cstring>
#ifdef _WIN32
#include "platform/signal.hpp"
#include "platform/win_internal.hpp"
#endif
#include <set>
#ifndef _WIN32
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace fidenne {

namespace {
bool valid_request_id(const std::string& s) {
    if (s.size() != 26) return false;
    for (char c : s) {
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z');
        if (!ok || c == 'i' || c == 'l' || c == 'o' || c == 'u') return false;
    }
    return true;
}
} // namespace

#ifdef _WIN32
void AdminServer::receive_supervisor(detail::AdminStop& child, platform::IpcConn& pipe,
                                     const AuthorityProbe& current) {
    if (!current || !core_.server) return;
    child.receive(pipe, std::cref(current), [&](uint32_t pid) {
        return core_.cfg.parent_pid == pid && platform::detail::live_parent_matches(pid);
    }, [&](const std::function<bool()>& recheck) {
        return core_.server->reserve_idle_exit(recheck);
    }, platform::detail::request_supervisor_stop);
}

namespace {
struct MarkerOps {
    OVERLAPPED ov{};

    bool open() noexcept {
        ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        return ov.hEvent != nullptr;
    }
    bool matches(detail::MarkerPipe pipe, uint32_t pid) const noexcept {
        ULONG client = 0;
        return GetFileType(pipe.output) == FILE_TYPE_PIPE &&
               GetNamedPipeClientProcessId(pipe.output, &client) && client == pid &&
               GetProcessId(pipe.parent) == pid && WaitForSingleObject(pipe.parent, 0) == WAIT_TIMEOUT &&
               platform::detail::supervisor_cleanup_matches(pid);
    }
    detail::MarkerStart write(HANDLE output, std::string_view bytes) noexcept {
        DWORD written = 0;
        if (WriteFile(output, bytes.data(), static_cast<DWORD>(bytes.size()), &written, &ov))
            return detail::MarkerStart::Complete;
        return GetLastError() == ERROR_IO_PENDING ? detail::MarkerStart::Pending : detail::MarkerStart::Failed;
    }
    bool completed_before_parent(HANDLE parent, DWORD timeout) const noexcept {
        HANDLE handles[] = {parent, ov.hEvent};
        return WaitForMultipleObjects(2, handles, FALSE, timeout) == WAIT_OBJECT_0 + 1;
    }
    void cancel_and_drain(HANDLE output) noexcept {
        DWORD ignored = 0;
        CancelIoEx(output, &ov);
        // Cancellation may race completion. Keep OVERLAPPED/event alive until
        // terminal completion in either case and never retry the transfer.
        GetOverlappedResult(output, &ov, &ignored, TRUE);
    }
    bool exact(HANDLE output, size_t expected) noexcept {
        DWORD written = 0;
        return GetOverlappedResult(output, &ov, &written, TRUE) && written == expected;
    }
    bool close() noexcept { return CloseHandle(ov.hEvent) != FALSE; }
};
} // namespace

bool AdminServer::finish_supervisor(detail::AdminStop& child, detail::SupervisorCleanup cleanup,
                                    const AuthorityProbe& current, detail::MarkerPipe pipe) {
    MarkerOps ops;
    detail::MarkerSink<MarkerOps> sink(pipe, ops);
    return child.finish_to(cleanup, [&] { return current ? current() : detail::AdminAuthority{}; },
        platform::detail::supervisor_cleanup_matches, sink);
}
#endif

AdminServer::~AdminServer() { stop(); }

bool AdminServer::start() {
#ifdef _WIN32
    pipe_ = platform::IpcServer::listen(platform::admin_endpoint(core_.cfg.config_dir));
    if (!pipe_) return false;
#else
    std::string path = core_.cfg.admin_socket();
    mkdirs(core_.cfg.run_dir(), 0700);
    ::chmod(core_.cfg.run_dir().c_str(), 0700);
    ::unlink(path.c_str());
    fd_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_un sa{};
    sa.sun_family = AF_UNIX;
    if (path.size() >= sizeof sa.sun_path) return false;
    std::memcpy(sa.sun_path, path.c_str(), path.size() + 1);
    mode_t old = ::umask(0177);
    int rc = ::bind(fd_, reinterpret_cast<sockaddr*>(&sa), sizeof sa);
    ::umask(old);
    if (rc != 0 || ::listen(fd_, 8) != 0) { ::close(fd_); fd_ = -1; return false; }
    ::chmod(path.c_str(), 0600);
#endif
    th_ = std::thread([this] { loop(); });
    return true;
}

void AdminServer::stop() {
    if (stop_.exchange(true)) return;
#ifdef _WIN32
    if (pipe_) pipe_->close();
    if (th_.joinable()) th_.join();
#else
    wake_.wake();
    if (th_.joinable()) th_.join();
    if (fd_ >= 0) { ::close(fd_); ::unlink(core_.cfg.admin_socket().c_str()); fd_ = -1; }
#endif
}

// For all words at once: every argument is a string, except the list and the object of the settings words (their content
// is checked by AdminRpc::args_ok). json::value() on another type would end the process (JSON_NOEXCEPTION).
bool well_typed(const json& req) {
    if (!req.is_object()) return false;   // also a line that is not JSON
    std::string cmd = req.contains("cmd") && req["cmd"].is_string() ? req["cmd"].get<std::string>() : std::string();
    for (auto& [k, v] : req.items()) {
        if (v.is_string()) continue;
        if (k == "keys" && cmd == "settings.get") continue;      // the list of the settings word
        if (k == "values" && cmd == "settings.set") continue;    // the object of the settings word
        return false;
    }
    return true;
}

json unique_binding_addresses(const json& bindings) {
    json out = json::array();
    if (!bindings.is_array()) return out;
    std::set<std::string> seen;
    for (auto& b : bindings) {
        if (!b.is_object() || !b.contains("ip") || !b["ip"].is_string()) continue;
        std::string ip = b["ip"].get<std::string>();
        if (!ip.empty() && seen.insert(ip).second) out.push_back(ip);
    }
    return out;
}

void AdminServer::loop() {
    while (!stop_) {
#ifdef _WIN32
        // Block until a client arrives or stop(): close() sets stop_ev, which wakes accept() at once.
        // Polling with a timeout here woke twice a second and recreated kernel I/O objects while idle (W-06).
        auto client = pipe_->accept(-1);
        if (!client) continue;
        if (stop_) break;
        std::string line;
        if (!client->read_line(line, 4096, 5000)) continue;
#else
        const bool has_wake = wake_.ok();
        pollfd pf[2];
        nfds_t nfds = 1;
        pf[0] = {fd_, POLLIN, 0};
        if (has_wake) pf[nfds++] = {wake_.fd(), POLLIN, 0};
        if (::poll(pf, nfds, has_wake ? -1 : 500) <= 0) continue;
        if (has_wake && (pf[1].revents & POLLIN)) wake_.drain();
        if (stop_) break;
        if (!(pf[0].revents & POLLIN)) continue;
        int c = ::accept4(fd_, nullptr, nullptr, SOCK_CLOEXEC);
        if (c < 0) continue;
        timeval tv{5, 0};
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        std::string line;
        char ch;
        while (line.size() < 4096 && ::read(c, &ch, 1) == 1 && ch != '\n') line += ch;
#endif
        json req = json::parse(line, nullptr, false);
        json resp = well_typed(req) ? handle(req) : json({{"ok", false}, {"error", "bad_request"}});
        std::string out = resp.dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
#ifdef _WIN32
        client->write_all(out.data(), out.size(), 5000);
#else
        size_t put = 0;
        while (put < out.size()) { ssize_t w = ::write(c, out.data() + put, out.size() - put); if (w <= 0) break; put += size_t(w); }
        ::close(c);
#endif
    }
}

json AdminServer::status() {
    json roots = json::array();
    {
        std::lock_guard<std::mutex> g(core_.lib_mu);
        Stmt s = core_.lib_db.shared_read("SELECT r.root_id, r.canonical_path, r.status, r.last_scan_at, "
                                   "(SELECT count(*) FROM tracks t WHERE t.root_id=r.root_id AND t.status<>'missing') FROM library_roots r");
        while (s.step()) roots.push_back({{"root_id", s.text(0)}, {"path", s.text(1)}, {"status", s.text(2)}, {"last_scan_at", s.i64(3)}, {"tracks", s.i64(4)}});
    }
    json kept = json::array();
    for (auto& n : core_.health.library_kept_backups) if (fileops::access((core_.cfg.backup_dir() + "/" + n).c_str(), F_OK) == 0) kept.push_back(n);
    json j = {{"ok", true}, {"version", kVersion}, {"core_id", core_.core_id}, {"serve_enabled", core_.cfg.serve_enabled},
              {"bind_mode", core_.live.bind() == BindMode::LanOnly ? "lan_only" : "lan_and_tailscale"},
              {"uptime_sec", (now_unix_ms() - core_.health.started_ms) / 1000},
              {"db", {{"library", core_.health.library_db_outcome}, {"auth", core_.auth.quick_check() ? "ok" : "check_failed"},
                      {"library_put_aside", library_put_aside(core_.cfg.library_db())}, {"library_damaged", core_.lib_db.damaged()},
                      {"library_kept_backups", kept}}},
              {"roots", roots}, {"library", core_.library->health_summary()}, {"scanner", core_.scanner->status_json()},
              {"disk_warning", bool(core_.health.disk_warning)}, {"disk_free_mb", int64_t(core_.health.disk_free_mb)},
              {"art_cache_bytes", core_.art->total_bytes()}};
    j["server"] = core_.server ? core_.server->status_json() : json({{"bindings", json::array()}, {"sessions", 0}, {"streams", 0}, {"transcodes", 0}});
    const json& srv = j["server"];
    j["addresses"] = unique_binding_addresses(srv.is_object() && srv.contains("bindings") ? srv["bindings"] : json::array());
    return j;
}

json AdminServer::handle(const json& req) {
    auto fail = [](const std::string& code) { return json{{"ok", false}, {"error", code}}; };
    if (core_.server && !core_.server->local_admin_open()) return fail("busy");
    if (!req.is_object() || !req.contains("cmd") || !req["cmd"].is_string()) return fail("bad_request");
    std::string cmd = req["cmd"].get<std::string>();
    if (cmd == "status") return status();
    if (cmd == "pair.open") {
        if (!core_.server) return fail("serve_disabled");
        Role role = Role::Admin;
        if (req.contains("role")) {
            if (!req["role"].is_string()) return fail("bad_request");
            auto r = role_from_name(req["role"].get<std::string>());
            if (!r || (*r != Role::Admin && *r != Role::Listener)) return fail("bad_request");
            role = *r;
        }
        std::string code, err;
        json j = core_.server->open_pairing(code, err, role);
        if (!err.empty()) { j["ok"] = false; j["error"] = err; return j; }
        j["ok"] = true;
        return j;
    }
    if (cmd == "pair.status") {
        if (!core_.server) return fail("serve_disabled");
        json j = core_.server->pairing_status(); j["ok"] = true; return j;
    }
    if (cmd == "pair.close") {
        if (!core_.server) return fail("serve_disabled");
        bool was = core_.server->close_pairing();
        return {{"ok", true}, {"was_open", was}};
    }
    if (cmd == "pairing.requests") {
        if (!core_.server) return fail("serve_disabled");
        json a = json::array();
        for (auto& r : core_.server->approvals().list())
            a.push_back({{"request_id", r.request_id}, {"name", r.name}, {"platform", r.platform}, {"sas", r.sas},
                         {"peer_class", r.peer_class}, {"expires_in_sec", r.expires_in_sec}});
        return {{"ok", true}, {"requests", a}};
    }
    if (cmd == "pairing.approve") {
        if (!core_.server) return fail("serve_disabled");
        if (!req.contains("request_id") || !req["request_id"].is_string()) return fail("bad_request");
        std::string id = req["request_id"].get<std::string>();
        if (!valid_request_id(id)) return fail("bad_request");
        Role role = Role::Listener;
        if (req.contains("role")) {
            if (!req["role"].is_string()) return fail("bad_request");
            auto r = role_from_name(req["role"].get<std::string>());
            if (!r || (*r != Role::Admin && *r != Role::Listener)) return fail("bad_request");
            role = *r;
        }
        std::string device_id;
        std::string code = core_.server->approvals().approve(id, role, device_id);
        if (!code.empty()) return fail(code);
        return {{"ok", true}, {"device_id", device_id}};
    }
    if (cmd == "pairing.deny") {
        if (!core_.server) return fail("serve_disabled");
        if (!req.contains("request_id") || !req["request_id"].is_string()) return fail("bad_request");
        std::string id = req["request_id"].get<std::string>();
        if (!valid_request_id(id)) return fail("bad_request");
        std::string code = core_.server->approvals().deny(id);
        if (!code.empty()) return fail(code);
        return {{"ok", true}};
    }
    if (cmd == "claim.open") {
        if (core_.cfg.host_type == "app") return fail("unsupported");
        if (!core_.server) return fail("serve_disabled");
        std::string err = core_.server->open_claim(false);
        if (!err.empty()) return fail(err);
        return {{"ok", true}, {"expires_in_sec", core_.server->claim_expires_in_sec()}};
    }
    if (cmd == "devices.list") {
        std::set<std::string> online = core_.server ? core_.server->online_devices() : std::set<std::string>{};
        auto playing = core_.server ? core_.server->playing_devices() : std::map<std::string, json>{};
        json d = json::array();
        for (auto& r : core_.auth.devices()) {  // v1.1 adds name, platform, role (ADMIN.md §8)
            auto p = playing.find(r.device_id);
            d.push_back({{"device_id", r.device_id}, {"created_at", r.created_at}, {"last_seen_at", r.last_seen_at},
                         {"last_seen_ms", r.last_seen_at ? json(r.last_seen_at * 1000) : json(nullptr)},
                         {"online", online.count(r.device_id) > 0},
                         {"revoked", r.revoked_at != 0}, {"key_fp", r.device_pub_fp.substr(0, 16)},
                         {"name", r.name ? json(*r.name) : json(nullptr)}, {"platform", r.platform ? json(*r.platform) : json(nullptr)},
                         {"role", role_name(r.role)},
                         {"playing", p == playing.end() ? json(nullptr) : p->second}});
        }
        return {{"ok", true}, {"devices", d}};
    }
    if (cmd == "devices.revoke") {
        if (!req.contains("device_id") || !req["device_id"].is_string()) return fail("bad_request");
        std::string id = req["device_id"].get<std::string>();
        if (id.empty() || id.size() > 40) return fail("bad_request");
        auto dev = core_.auth.device(id);
        if (!dev) return {{"ok", false}, {"error", "not_found"}};
        if (dev->revoked_at) return {{"ok", false}, {"error", "already_revoked"}};
        // The owner is never revoked, not even from the shell: transfer first or reopen the claim (§5.1).
        if (dev->role == Role::Owner) return {{"ok", false}, {"error", "forbidden"}};
        int64_t t0 = mono_ms();
        DbResult r = core_.server ? core_.server->revoke_device(id) : core_.auth.revoke(id);
        if (r == DbResult::Forbidden) return {{"ok", false}, {"error", "forbidden"}};
        if (r == DbResult::NotFound) return {{"ok", false}, {"error", "already_revoked"}};
        if (r == DbResult::Failed) return {{"ok", false}, {"error", "busy"}};
        return {{"ok", true}, {"elapsed_ms", mono_ms() - t0}};
    }
    if (cmd == "rescan") {
        bool started = core_.scanner->request_scan();
        return {{"ok", true}, {"started", started}, {"note", started ? "scan_requested" : "already_running"}};
    }
    if (cmd == "diag.export") {
        std::string p = export_diag_bundle(core_, status());
        if (p.empty()) return {{"ok", false}, {"error", "export_failed"}};
        return {{"ok", true}, {"path", p}};
    }
    if (core_.admin_rpc)   // v1.1 socket words: folders.*, settings.*, devices.set_role (C-03)
        if (auto r = core_.admin_rpc->socket_command(req)) return *r;
    return {{"ok", false}, {"error", "unknown_command"}};
}

} // namespace fidenne
