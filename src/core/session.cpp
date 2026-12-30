// SPDX-License-Identifier: GPL-3.0-only
// Sessions: control-plane login (auth), session registry, tickets/streams, revoke, media plane.
#include "server_internal.hpp"
#include "admin_rpc.hpp"
#include "pre_auth.hpp"
#include "control.hpp"
#include "media.hpp"
#include "common/log.hpp"
#include "common/util.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <openssl/crypto.h>
#include "platform/files.hpp"
#include "platform/power.hpp"
#ifndef _WIN32
#include <unistd.h>
#endif

namespace fidenne {

using detail::cat;
using detail::refused;
using detail::send_json;

bool json_depth_ok(const std::string& s, int max_depth) {
    int depth = 0;
    bool in_str = false, esc = false;
    for (char c : s) {
        if (in_str) {
            if (esc) esc = false;
            else if (c == '\\') esc = true;
            else if (c == '"') in_str = false;
            continue;
        }
        if (c == '"') in_str = true;
        else if (c == '{' || c == '[') { if (++depth > max_depth) return false; }
        else if (c == '}' || c == ']') --depth;
    }
    return true;
}

bool Server::try_auth(TlsConn& c, const json& args, const Bytes& nonce, const Bytes& exporter, std::shared_ptr<Session>& out, std::string& code) {
    std::string device_id = args.value("device_id", ""), token = args.value("token", "");
    auto sig = base64url_decode(args.value("sig", ""));
    if (device_id.empty() || device_id.size() > 40 || token.empty() || token.size() > 64 || !sig) { code = "bad_request"; return false; }
    auto dev = core_.auth.device(device_id);
    if (!dev) { code = "unauthenticated"; return false; }
    if (dev->revoked_at) { code = "revoked"; return false; }
    std::string h = to_hex(sha256(token));
    if (h.size() != dev->token_hash.size() || !const_time_eq(reinterpret_cast<const uint8_t*>(h.data()), reinterpret_cast<const uint8_t*>(dev->token_hash.data()), h.size())) {
        code = "unauthenticated"; return false;
    }
    EVP_PKEY* pub = pkey_from_spki_der(dev->device_pub);
    if (!pub) { code = "unauthenticated"; return false; }
    std::string label = "fidenne-auth-v1";
    Bytes msg = cat({{label.data(), label.size()}, {nonce.data(), nonce.size()}, {exporter.data(), exporter.size()}});
    bool ok = ecdsa_verify_sha256(pub, msg, *sig);
    pkey_free(pub);
    if (!ok) { code = "unauthenticated"; return false; }
    {
        // Reserve the slot in the same critical section as the count, so
        // parallel logins cannot all pass the check before any is registered.
        std::lock_guard<std::mutex> g(reg_mu_);
        if (!unauth_conns_.count(&c) || !idle_exit_.reserve_auth_locked(admission_locked(), core_.cfg.max_control_sessions)) {
            code = "busy_session";
            return false;
        }
    }
    int64_t gen = core_.auth.bump_session(device_id);
    if (gen < 0) {
        std::lock_guard<std::mutex> g(reg_mu_);
        idle_exit_.finish_auth_locked(admission_locked());
        code = "revoked";
        return false;
    }
    auto s = std::make_shared<Session>();
    s->device_id = device_id;
    s->session_gen = gen;
    s->role = dev->role;
    s->conn = &c;
    s->last_refill_ms = mono_ms();
    bool registered = false;
    presence_.update(device_id, [&] {
        std::lock_guard<std::mutex> g(reg_mu_);
        if (!idle_exit_.finish_auth_locked(admission_locked())) {
            // A concurrent normal stop may have won while the database was busy.
            // Preserve the presence of any other live session for this device.
            for (const auto& entry : sessions_)
                if (!entry.second->closed && entry.second->device_id == device_id) return true;
            return false;
        }
        s->sid = next_sid_++;
        sessions_[s->sid] = s;
        registered = true;
        return true;
    }, [this](const json& data) { publish_event("devices", data); });
    if (!registered) { code = "busy_session"; return false; }
    out = s;
    log::info("session_open", {{"device", device_id.substr(0, 8)}, {"gen", gen}});
    return true;
}

void Server::end_session(const std::shared_ptr<Session>& s) {
    // Keep file cleanup and stream shutdown outside the presence turn.
    {
        std::lock_guard<std::mutex> g(reg_mu_);
        s->closed = true;
        for (auto it = tickets_.begin(); it != tickets_.end();) { if (it->second.sid == s->sid) { drop_ticket_file(it->second); it = tickets_.erase(it); } else ++it; }
        for (auto& [id, st] : streams_) if (st.sid == s->sid) { *st.cancel = true; st.conn->abort(); }
    }
    presence_.update(s->device_id, [&] {
        std::lock_guard<std::mutex> g(reg_mu_);
        sessions_.erase(s->sid);
        bool another = false;
        for (auto& [sid, o] : sessions_) if (!o->closed && o->device_id == s->device_id) { another = true; break; }
        if (!another) playing_device_gone(playing_, s->device_id);
        return another;
    }, [this](const json& data) { publish_event("devices", data); });
}

std::vector<std::shared_ptr<Session>> Server::event_sessions() {
    std::vector<std::shared_ptr<Session>> v;
    std::lock_guard<std::mutex> g(reg_mu_);
    for (auto& [sid, s] : sessions_) if (!s->closed) v.push_back(s);
    return v;
}

void Server::publish_event(const std::string& topic, const json& data) {
    for (auto& s : event_sessions()) s->events.offer(topic, data);
}

bool Server::event_wanted(const std::string& topic) {
    for (auto& s : event_sessions()) if (s->events.wants(topic)) return true;
    return false;
}

bool Server::needs_fast_tick() {
    if (event_wanted("health")) return true;
    {
        std::lock_guard<std::mutex> g(pair_mu_);
        // Non-empty also covers a window whose time just ran out, until tick() removes and announces it.
        if (!pair_code_.empty() || !claim_.code().empty()) return true;
    }
    return approvals_->has_pending();
}

void Server::restrict_events(const std::string& device_id) {
    for (auto& s : event_sessions()) if (s->device_id == device_id) s->events.restrict_to_listener();
}

void Server::drop_ticket_file(const Ticket& t) {
    if (t.kind == "diag" && !t.path.empty()) fileops::unlink(t.path.c_str());
}

void Server::control_session(std::unique_ptr<TlsConn> conn, const std::function<void()>& release_unauth) {
    const uint64_t conn_id = next_conn_++;
    struct ApprovalsGone {
        ApprovalBook* book;
        uint64_t conn;
        ~ApprovalsGone() { if (book) book->gone(conn); }
    } approvals_gone{approvals_.get(), conn_id};

    WsConn ws(*conn, true);
    auto exporter = conn->exporter();
    if (!exporter) return;
    Bytes nonce = random_bytes(32);
    {
        std::lock_guard<std::mutex> g(reg_mu_);
        unauth_conns_[conn.get()] = true;
    }
    bool unauth_released = false;
    auto release_once = [&] {
        if (!unauth_released) { unauth_released = true; release_unauth(); }
    };
    int64_t released_at_ms = 0;

    bool add_open = false, claim_open = false;
    int claim_left = 0;
    {
        std::lock_guard<std::mutex> g(pair_mu_);
        int64_t now = mono_ms();
        add_open = !pair_code_.empty() && now < pair_expires_ms_;
        claim_open = claim_.is_open(now);
        if (claim_open) claim_left = claim_.expires_in_sec(now);
    }
    const bool claimed_now = claimed_cache_.load();
    // Read by anyone who reaches the port: only what §2 and §8.4 list.
    json hello = {{"type", "hello"}, {"protocol", kProtocolControl}, {"core_id", core_.core_id},
                  {"nonce", base64url(nonce.data(), nonce.size())}, {"pairing_open", add_open || claim_open},
                  {"claimed", claimed_now}, {"features", features_json()}};
    if (claim_open) hello["claim_expires_in_sec"] = claim_left;
    send_json(ws, hello);

    std::shared_ptr<Session> session;
    int64_t idle_since = mono_ms();
    ControlHandler handler(*this, core_);
    json reveal_id = nullptr;   // outer pair.reveal id while waiting for the admin decision
    auto wipe_str = [](std::string& s) {
        if (!s.empty()) { OPENSSL_cleanse(s.data(), s.size()); s.clear(); }
    };

    while (!stop_) {
        if (session && session->closed) break;
        if (!session && released_at_ms > 0 && mono_ms() - released_at_ms >= 150000) break;

        if (!reveal_id.is_null()) {
            // Waiting for the admin's decision: no 30 s idle limit, but the 150 s cap above still runs.
            ApprovalOutcome o = approvals_->take_outcome(conn_id);
            if (o.kind == ApprovalOutcome::Approved || o.kind == ApprovalOutcome::Denied || o.kind == ApprovalOutcome::Expired) {
                if (o.kind == ApprovalOutcome::Approved) {
                    json resp = {{"id", reveal_id}, {"result", "ok"},
                                 {"data", {{"device_id", o.device_id}, {"token", o.token}, {"core_id", core_.core_id},
                                           {"server_proof", o.server_proof}, {"role", std::string(role_name(o.role))}}}};
                    bool sent = send_json(ws, resp);
                    wipe_str(o.token);
                    wipe_str(o.server_proof);
                    if (!sent) {
                        approvals_->undelivered(conn_id);
                        break;
                    }
                    log::info("pair_answered", {{"result", "approved"}});
                } else if (o.kind == ApprovalOutcome::Denied) {
                    send_json(ws, refused(reveal_id, "denied"));
                    log::info("pair_answered", {{"result", "denied"}});
                } else {
                    send_json(ws, refused(reveal_id, "expired"));
                    log::info("pair_answered", {{"result", "expired"}});
                }
                reveal_id = nullptr;
                idle_since = mono_ms();
                continue;
            }
            if (o.kind == ApprovalOutcome::Gone) break;
            if (!conn->wait_readable(250)) {
                if (conn->aborted() || stop_) break;
                continue;
            }
            if (!session && released_at_ms > 0 && mono_ms() - released_at_ms >= 150000) break;
            std::string msg;
            auto op = ws.recv(msg, 64 * 1024);
            if (op != WsConn::Op::Text) {
                if (op == WsConn::Op::Binary) ws.send_close(1003);
                break;
            }
            if (!json_depth_ok(msg, 16)) { send_json(ws, refused(nullptr, "bad_request")); continue; }
            json req = json::parse(msg, nullptr, false);
            if (req.is_discarded() || !req.is_object() || !req.contains("cmd") || !req["cmd"].is_string() || !req.contains("id") ||
                !(req["id"].is_number_integer() || (req["id"].is_string() && req["id"].get<std::string>().size() <= 64))) {
                send_json(ws, refused(req.is_object() && req.contains("id") ? req["id"] : json(nullptr), "bad_request"));
                continue;
            }
            bool extra = false;
            for (auto& [k, v] : req.items()) if (k != "id" && k != "cmd" && k != "args") extra = true;
            json args = req.contains("args") ? req["args"] : json::object();
            if (extra || !args.is_object()) { send_json(ws, refused(req["id"], "bad_request")); continue; }
            if (std::string(req["cmd"]) == "pair.reveal") {
                if (!pre_auth_args_ok("pair.reveal", args).empty()) { send_json(ws, refused(req["id"], "bad_request")); continue; }
            }
            send_json(ws, refused(req["id"], "busy"));
            continue;
        }

        const bool asked = approvals_->has(conn_id);
        int64_t idle_limit = session ? 600000 : 30000;
        const bool watch = session && !session->events.topics().empty();
        if (watch && !session->events.poll(*core_.scanner, mono_ms(), [&](const json& f) {
                return ws.send_text(f.dump(-1, ' ', false, json::error_handler_t::replace));
            })) break;
        if (!conn->wait_readable(watch ? 500 : 1000)) {
            if (conn->aborted() || mono_ms() - idle_since > idle_limit) break;
            if (!session && released_at_ms > 0 && mono_ms() - released_at_ms >= 150000) break;
            continue;
        }
        if (!session && released_at_ms > 0 && mono_ms() - released_at_ms >= 150000) break;
        std::string msg;
        auto op = ws.recv(msg, 64 * 1024);
        if (op != WsConn::Op::Text) {
            if (op == WsConn::Op::Binary) ws.send_close(1003);
            break;
        }
        idle_since = mono_ms();
        if (!json_depth_ok(msg, 16)) { send_json(ws, refused(nullptr, "bad_request")); continue; }
        json req = json::parse(msg, nullptr, false);
        if (req.is_discarded() || !req.is_object() || !req.contains("cmd") || !req["cmd"].is_string() || !req.contains("id") ||
            !(req["id"].is_number_integer() || (req["id"].is_string() && req["id"].get<std::string>().size() <= 64))) {
            send_json(ws, refused(req.is_object() && req.contains("id") ? req["id"] : json(nullptr), "bad_request"));
            continue;
        }
        bool extra = false;
        for (auto& [k, v] : req.items()) if (k != "id" && k != "cmd" && k != "args") extra = true;
        json args = req.contains("args") ? req["args"] : json::object();
        if (extra || !args.is_object()) { send_json(ws, refused(req["id"], "bad_request")); continue; }
        std::string cmd = req["cmd"];
        if (!session) {
            std::string code;
            if (cmd == "pair") {
                if (!pre_auth_args_ok(cmd, args).empty()) { send_json(ws, refused(req["id"], "bad_request")); continue; }
                if (asked) { send_json(ws, refused(req["id"], "busy")); continue; }
                json data;
                if (try_pair(*conn, args, *exporter, data, code)) {
                    send_json(ws, {{"id", req["id"]}, {"result", "ok"}, {"data", data}});
                    continue;
                }
                json err_data = (code == "pairing_locked") ? data : json(nullptr);
                send_json(ws, refused(req["id"], code, err_data));
                if (code == "pairing_locked") break;
                continue;
            }
            if (cmd == "pair.request") {
                Bytes spki, commit;
                std::string name, platform;
                if (!pair_request_args_ok(args, spki, commit, name, platform)) {
                    send_json(ws, refused(req["id"], "bad_request"));
                    continue;
                }
                std::string cls = peer_class(*conn);
                if (cls != "lan" && cls != "tailscale") {
                    send_json(ws, refused(req["id"], "not_lan"));
                    continue;
                }
                if (!core_.claimed()) {
                    send_json(ws, refused(req["id"], "not_claimed"));
                    continue;
                }
                json data = json::object();
                std::string err = approvals_->request(conn_id, source_key(conn->peer_ip()), cls, spki, commit, name, platform, data);
                if (!err.empty()) { send_json(ws, refused(req["id"], err)); continue; }
                send_json(ws, {{"id", req["id"]}, {"result", "accepted"}, {"data", data}});
                log::info("pair_requested", {{"peer_class", cls}, {"platform", platform}});
                release_once();
                released_at_ms = mono_ms();
                continue;
            }
            if (cmd == "pair.reveal") {
                std::string req_id;
                Bytes dn, sig;
                if (!pair_reveal_args_ok(args, req_id, dn, sig)) {
                    send_json(ws, refused(req["id"], "bad_request"));
                    continue;
                }
                if (!reveal_id.is_null()) { send_json(ws, refused(req["id"], "busy")); continue; }
                std::string err = approvals_->reveal(conn_id, req_id, dn, sig, *exporter);
                if (!err.empty()) { send_json(ws, refused(req["id"], err)); continue; }
                send_json(ws, {{"id", req["id"]}, {"result", "accepted"}, {"data", {{"state", "pending"}}}});
                reveal_id = req["id"];
                continue;
            }
            if (cmd == "auth") {
                if (!pre_auth_args_ok(cmd, args).empty()) { send_json(ws, refused(req["id"], "bad_request")); continue; }
                if (asked) { send_json(ws, refused(req["id"], "busy")); continue; }
                if (try_auth(*conn, args, nonce, *exporter, session, code)) {
                    { std::lock_guard<std::mutex> g(reg_mu_); unauth_conns_.erase(conn.get()); }
                    release_once();
                    released_at_ms = 0;
                    conn->set_timeouts(30000, 30000);
                    send_json(ws, {{"id", req["id"]}, {"result", "ok"},
                                   {"data", {{"session_gen", session->session_gen}, {"core_id", core_.core_id}, {"role", role_name(session->role)}}}});
                    continue;
                }
                send_json(ws, refused(req["id"], code));
                break;   // one auth attempt per connection
            }
            send_json(ws, refused(req["id"], "unauthenticated"));
            continue;
        }
        handler.handle(*session, ws, req["id"], cmd, args);
    }
    { std::lock_guard<std::mutex> g(reg_mu_); unauth_conns_.erase(conn.get()); }
    if (session) { end_session(session); log::info("session_closed", {{"device", session->device_id.substr(0, 8)}}); }
    ws.send_close(1000);
}

void Server::cancel_ticket_or_stream(const std::string& ticket_id, const std::string& device_id, bool& found) {
    // Only the device that asked for a ticket may cancel it or its stream.
    found = false;
    std::lock_guard<std::mutex> g(reg_mu_);
    for (auto it = tickets_.begin(); it != tickets_.end(); ++it)
        if (it->second.ticket_id == ticket_id && it->second.device_id == device_id) { drop_ticket_file(it->second); tickets_.erase(it); found = true; break; }
    for (auto& [id, st] : streams_)
        if (st.ticket_id == ticket_id && st.device_id == device_id) { *st.cancel = true; found = true; }
}

DbResult Server::revoke_device(const std::string& device_id) {
    DbResult r = core_.auth.revoke(device_id);
    if (r == DbResult::Forbidden) return r;   // the owner keeps its connections
    int closed = close_device(device_id);     // also when the write failed: a refusal is never silent
    if (r == DbResult::Ok) publish_event("devices", {{"change", "revoked"}, {"device_id", device_id}});
    log::info("device_revoked", {{"device", device_id.substr(0, 8)}, {"sockets_closed", int64_t(closed)}, {"ok", int64_t(r == DbResult::Ok)}});
    return r;
}

int Server::close_device(const std::string& device_id) {
    int closed = 0;
    std::lock_guard<std::mutex> g(reg_mu_);
    for (auto& [sid, s] : sessions_) if (s->device_id == device_id) { s->closed = true; s->conn->abort(); ++closed; }
    for (auto& [id, st] : streams_) if (st.device_id == device_id) { *st.cancel = true; st.conn->abort(); ++closed; }
    for (auto it = tickets_.begin(); it != tickets_.end();) { if (it->second.device_id == device_id) { drop_ticket_file(it->second); it = tickets_.erase(it); } else ++it; }
    playing_device_gone(playing_, device_id);
    return closed;
}

int Server::device_sockets(const std::string& device_id) {
    int n = 0;
    std::lock_guard<std::mutex> g(reg_mu_);
    for (auto& [sid, s] : sessions_) if (s->device_id == device_id && !s->closed) ++n;
    for (auto& [id, st] : streams_) if (st.device_id == device_id) ++n;
    return n;
}

std::set<std::string> Server::online_devices() {
    std::set<std::string> out;
    std::lock_guard<std::mutex> g(reg_mu_);
    for (auto& [sid, s] : sessions_) if (!s->closed) out.insert(s->device_id);
    return out;
}

// PROTOCOL.md §7.4: the listener's class and the peer's class must agree.
std::string Server::conn_class_locked(const std::string& local_ip, const std::string& peer_ip) const {
    auto it = listener_class_.find(local_ip);
    if (it == listener_class_.end()) return "other";
    AddrClass pc = classify_ip(peer_ip);
    if (it->second == "lan" && pc == AddrClass::Lan) return "lan";
    if (it->second == "tailscale" && pc == AddrClass::Tailscale) return "tailscale";
    return "other";
}

std::string Server::peer_class(const TlsConn& c) {
    std::lock_guard<std::mutex> g(bind_mu_);
    return conn_class_locked(c.local_ip(), c.peer_ip());
}

std::map<std::string, json> Server::playing_devices() {
    const int64_t now = mono_ms();
    std::lock_guard<std::mutex> g(reg_mu_);
    return playing_json(playing_, now);
}

bool Server::can_start_device_stream(const std::vector<std::pair<std::string, bool>>& active,
                                     const std::string& device_id, int max_devices) {
    if (max_devices <= 0) return true;
    std::set<std::string> others;
    int own = 0;
    for (auto& [dev, diag] : active) {
        if (diag) continue;
        if (dev == device_id) { ++own; continue; }
        others.insert(dev);
    }
    return own ? own < 2 : int(others.size()) < max_devices;
}

PlayingTrack make_playing_track(const std::string& title, const std::string& artist,
                                const std::string& path, int64_t duration_ms,
                                uint64_t stream_id, int64_t now_ms) {
    PlayingTrack p;
    p.title = title;
    p.artist = artist;
    p.path = path;
    p.started_ms = now_ms;
    p.expires_ms = 0;
    if (duration_ms > 0) {
        constexpr int64_t kSlackMs = 5000;
        const int64_t headroom = std::numeric_limits<int64_t>::max() - duration_ms - kSlackMs;
        p.expires_ms = now_ms > headroom ? std::numeric_limits<int64_t>::max() : now_ms + duration_ms + kSlackMs;
    }
    p.stream_id = stream_id;
    return p;
}

Server::IdleReservation::Connection Server::IdleReservation::admit_connection_locked(Admission a) const {
    if (closed || a.stopping || a.workers < 0 || a.workers == std::numeric_limits<int>::max() || a.unauth < 0)
        return Connection::Denied;
    if (a.unauth >= 4) return Connection::Limit;
    ++a.unauth;
    ++a.workers;
    return Connection::Accepted;
}

bool Server::IdleReservation::reserve_auth_locked(Admission a, int limit) const {
    // A pairing request may already have released its unauth limit slot. The
    // connection thread and the registered control handshake still protect it.
    if (closed || a.stopping || a.workers <= 0 || a.unauth < 0 || a.reserved < 0 || a.reserved >= limit) return false;
    int live = a.reserved;
    for (const auto& entry : a.sessions) {
        if (!entry.second) return false;
        if (!entry.second->closed && ++live >= limit) return false;
    }
    ++a.reserved;
    return true;
}

bool Server::IdleReservation::finish_auth_locked(Admission a) const {
    if (a.reserved <= 0) return false;
    --a.reserved;
    return !closed && !a.stopping && a.workers > 0 && a.unauth >= 0;
}

detail::IdleReservation Server::IdleReservation::try_close_locked(
    Admission a, int64_t now, const std::map<uint64_t, ActiveStream>& streams,
    const std::map<std::string, Ticket>& tickets, bool diag_pending,
    const std::map<std::string, PlayingTrack>& playing, const std::function<bool()>& recheck) {
    using Result = detail::IdleReservation;
    if (closed || a.stopping || now < 0 || !recheck || a.workers < 0 || a.unauth < 0 || a.reserved < 0)
        return Result::Unknown;
    bool busy = a.workers != 0 || a.unauth != 0 || a.reserved != 0 || !a.sessions.empty() ||
                !a.handshakes.empty() || !a.pairing_and_approval_clear || !streams.empty() || diag_pending;
    for (const auto& entry : tickets) {
        const auto deadline = entry.second.expires_ms;
        // Redemption accepts equality. Leave expired diagnostic files to normal cleanup.
        if (deadline <= 0) return Result::Unknown;
        if (now <= deadline) busy = true;
    }
    for (const auto& entry : playing)
        if (!playing_expired(entry.second, now)) busy = true;
    // Only bounded local observations are allowed here. No RPC, database or re-entry.
    if (!recheck()) return Result::Unknown;
    if (busy) return Result::BusyStillServing;
    closed = true;
    return Result::Reserved;
}

detail::IdleReservation Server::IdleReservation::with_pairing_guard(
    std::mutex& turn, std::mutex& pair, const std::string& code, const ClaimWindow& claim,
    ApprovalBook& book, const std::function<detail::IdleReservation(bool)>& decide) {
    using Result = detail::IdleReservation;
    std::unique_lock<std::mutex> serial(turn, std::try_to_lock);
    if (!serial) return Result::Unknown;
    bool windows_clear;
    {
        std::lock_guard<std::mutex> lock(pair);
        // Include expired windows still awaiting cleanup. Never close them here.
        windows_clear = code.empty() && claim.code().empty();
    }
    std::unique_lock<std::mutex> approvals(book.mu_, std::try_to_lock);
    if (!approvals || book.sealed_) return Result::Unknown;
    const bool clear = windows_clear && !book.active_ && book.reqs_.empty() &&
                       book.outcomes_.empty() && book.delivered_approved_.empty();
    // recent_gone_ contains past notifications only. No DB or event publishing under book.mu_.
    const Result result = decide(clear);
    if (result == Result::Reserved) book.sealed_ = true;
    return result;
}

detail::IdleReservation Server::reserve_idle_exit(const std::function<bool()>& recheck) {
    if (!approvals_ || core_.cfg.host_type != "app" || !core_.cfg.serve_enabled)
        return detail::IdleReservation::Unknown;
    return IdleReservation::with_pairing_guard(pair_turn_mu_, pair_mu_, pair_code_, claim_, *approvals_,
        [&](bool clear) {
            std::lock_guard<std::mutex> lock(reg_mu_);
            auto a = admission_locked();
            a.pairing_and_approval_clear = clear;
            return idle_exit_.try_close_locked(a, mono_ms(), streams_, tickets_, diag_pending_, playing_, recheck);
        });
}

bool playing_expired(const PlayingTrack& p, int64_t now_ms) {
    return p.expires_ms > 0 && now_ms >= p.expires_ms;
}

void playing_stream_ended(std::map<std::string, PlayingTrack>& playing, const std::string& device_id, uint64_t stream_id) {
    auto it = playing.find(device_id);
    if (it != playing.end() && it->second.stream_id == stream_id && it->second.expires_ms == 0) playing.erase(it);
}

void playing_device_gone(std::map<std::string, PlayingTrack>& playing, const std::string& device_id) {
    playing.erase(device_id);
}

std::map<std::string, json> playing_json(std::map<std::string, PlayingTrack>& playing, int64_t now_ms) {
    std::map<std::string, json> out;
    for (auto it = playing.begin(); it != playing.end();) {
        if (playing_expired(it->second, now_ms)) { it = playing.erase(it); continue; }
        out[it->first] = json{{"title", it->second.title}, {"artist", it->second.artist}, {"path", it->second.path}};
        ++it;
    }
    return out;
}

std::map<std::string, std::string> Server::online_device_classes() {
    struct C { std::string device, local_ip, peer_ip; };
    std::vector<C> conns;
    {
        std::lock_guard<std::mutex> g(reg_mu_);
        for (auto& [sid, s] : sessions_)
            if (!s->closed && s->conn) conns.push_back({s->device_id, s->conn->local_ip(), s->conn->peer_ip()});
    }
    // bind_mu_ only after reg_mu_ is released: the two are never nested (C-03 review L4).
    std::map<std::string, std::string> out;
    auto rank = [](const std::string& c) { return c == "lan" ? 2 : c == "tailscale" ? 1 : 0; };
    std::lock_guard<std::mutex> g(bind_mu_);
    for (auto& c : conns) {
        std::string cls = conn_class_locked(c.local_ip, c.peer_ip);
        std::string& cur = out[c.device];
        if (cur.empty() || rank(cls) > rank(cur)) cur = cls;
    }
    return out;
}

std::vector<std::pair<std::string, std::string>> Server::bindings() {
    std::vector<std::pair<std::string, std::string>> v;
    std::lock_guard<std::mutex> g(bind_mu_);
    for (auto& kv : listeners_) {
        auto c = listener_class_.find(kv.first);
        v.push_back({kv.first, c == listener_class_.end() ? std::string("other") : c->second});
    }
    return v;
}

bool Server::on_tailscale_listener(const TlsConn& c) {
    std::lock_guard<std::mutex> g(bind_mu_);
    auto it = listener_class_.find(c.local_ip());
    return it != listener_class_.end() && it->second == "tailscale";
}

std::string Server::issue_diag_ticket(const std::string& device_id, uint64_t sid, int64_t gen,
                                      const std::function<std::string()>& make_bundle, json& data) {
    {
        std::lock_guard<std::mutex> g(reg_mu_);
        if (idle_exit_.closed) return "busy";
        for (auto it = tickets_.begin(); it != tickets_.end();) {
            if (mono_ms() > it->second.expires_ms) { drop_ticket_file(it->second); it = tickets_.erase(it); } else ++it;
        }
        if (diag_pending_) return "busy";                                         // another export is being built,
        for (auto& [h, t] : tickets_) if (t.kind == "diag") return "busy";       // is pending
        for (auto& [id, st] : streams_) if (st.diag) return "busy";              // or is being sent
        if (int(streams_.size()) >= core_.live.streams()) return "busy_stream";
        if (tickets_.size() >= 64) return "busy";
        diag_pending_ = true;
    }
    // The pending flag is cleared on every way out (a failing make_bundle must not leave exports busy).
    struct Pending { Server* s; bool armed = true; ~Pending() { if (armed) { std::lock_guard<std::mutex> g(s->reg_mu_); s->diag_pending_ = false; } } } pending{this};
    Bytes tb = random_bytes(32), ib = random_bytes(10);
    std::string ticket = base64url(tb.data(), tb.size());
    Ticket tk;
    tk.ticket_id = base32_crockford(ib.data(), ib.size(), true);
    tk.device_id = device_id; tk.sid = sid; tk.session_gen = gen;
    tk.kind = "diag";
    std::string built = make_bundle();   // outside the registry lock: reads logs and the library
    if (!built.empty()) {
        // A name of its own, so a CLI export in the same second cannot overwrite or remove it.
        // "-t-": a ticket bundle, swept at the next start if it was never fetched.
        tk.path = built.substr(0, built.rfind('/') + 1) + "fidenne-diag-t-" + tk.ticket_id + ".tar.gz";
        if (fileops::rename(built.c_str(), tk.path.c_str()) != 0) { fileops::unlink(built.c_str()); tk.path.clear(); }
    }
    std::lock_guard<std::mutex> g(reg_mu_);
    // diag_pending_ blocks idle reservation until publication under this same lock.
    diag_pending_ = false;
    pending.armed = false;
    if (tk.path.empty()) return "busy";
    tk.expires_ms = mono_ms() + 30000;
    tickets_[to_hex(sha256(ticket))] = tk;
    data = {{"stream_ticket", ticket}, {"ticket_id", tk.ticket_id}, {"expires_in_sec", 30}, {"stream_path", "/stream"}, {"kind", "diag"}};
    log::info("diag_ticket_issued");
    return "";
}

int Server::active_streams() { std::lock_guard<std::mutex> g(reg_mu_); return int(streams_.size()); }
int Server::active_transcodes() {
    std::lock_guard<std::mutex> g(reg_mu_);
    int n = 0;
    for (auto& [id, st] : streams_) if (st.transcode) ++n;
    return n;
}
int Server::active_sessions() { std::lock_guard<std::mutex> g(reg_mu_); return int(sessions_.size()); }

json Server::status_json() {
    json b = json::array();
    {
        std::lock_guard<std::mutex> g(bind_mu_);
        for (auto& [ip, fd] : listeners_) b.push_back({{"ip", ip}, {"port", core_.cfg.port}, {"class", listener_class_[ip]}});
    }
    return {{"bindings", b}, {"sessions", active_sessions()}, {"streams", active_streams()}, {"transcodes", active_transcodes()},
            {"pairing", pairing_status()}};
}

// ---------------- media plane ----------------
Server::StreamRegistration::~StreamRegistration() {
    std::lock_guard<std::mutex> lock(mu);
    streams.erase(id);
    if (ticket.kind != "diag") playing_stream_ended(playing, ticket.device_id, id);
}

void Server::media_session(std::unique_ptr<TlsConn> conn, const std::function<void()>& release_unauth) {
    WsConn ws(*conn, true);
    // Until the ticket is accepted the connection is unauthenticated: keep it
    // where stop() can abort it.
    { std::lock_guard<std::mutex> g(reg_mu_); unauth_conns_[conn.get()] = true; }
    struct Unreg { Server* s; TlsConn* c; ~Unreg() { std::lock_guard<std::mutex> g(s->reg_mu_); s->unauth_conns_.erase(c); } } unreg{this, conn.get()};
    if (stop_ || !conn->wait_readable(5000)) { ws.send_close(1008); return; }
    std::string msg;
    if (ws.recv(msg, 4096) != WsConn::Op::Text) return;
    json j = json::parse(msg, nullptr, false);
    auto fail = [&](const std::string& code) { send_json(ws, {{"type", "stream.end"}, {"bytes", 0}, {"reason", code}}); ws.send_close(1008); };
    if (j.is_discarded() || !j.is_object() || j.size() != 1 || !j.contains("ticket") || !j["ticket"].is_string()) { fail("bad_request"); return; }
    std::string th = to_hex(sha256(j["ticket"].get<std::string>()));
    Ticket t;
    uint64_t stream_id = 0;
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    const auto power = platform::power_policy();   // recheck on redemption, before taking reg_mu_
    // A diag bundle is single use like its ticket: removed on every way out of this function.
    struct DropFile { Ticket& t; ~DropFile() { drop_ticket_file(t); } } drop_file{t};
    std::string early_err;
    {
        std::lock_guard<std::mutex> g(reg_mu_);
        auto it = tickets_.find(th);
        if (idle_exit_.closed || it == tickets_.end()) {
            early_err = "ticket_invalid";
        } else {
            t = it->second;
            tickets_.erase(it);   // single use
            auto s = sessions_.find(t.sid);
            int streams = int(streams_.size()), trans = 0;
            for (auto& [id, st] : streams_) if (st.transcode) ++trans;
            if (mono_ms() > t.expires_ms) {
                early_err = "ticket_expired";
            } else if (s == sessions_.end() || s->second->closed || s->second->session_gen != t.session_gen) {
                early_err = "ticket_invalid";
            } else if (streams >= core_.live.streams()) {
                early_err = "busy_stream";
            } else if (core_.cfg.max_stream_devices > 0 && t.kind != "diag" &&
                       [&] {
                           std::vector<std::pair<std::string, bool>> active;
                           active.reserve(streams_.size());
                           for (auto& [id, st] : streams_) active.push_back({st.device_id, st.diag});
                           return !can_start_device_stream(active, t.device_id, core_.cfg.max_stream_devices);
                       }()) {
                early_err = "busy_stream";
            } else if (!power.allows_stream(t.transcode) || (t.transcode && trans >= core_.live.transcodes())) {
                early_err = "busy_transcode";
            } else {
                stream_id = next_stream_++;
                streams_[stream_id] = ActiveStream{t.ticket_id, t.device_id, t.sid, conn.get(), cancel, t.transcode, t.kind == "diag"};
            }
        }
    }
    if (!early_err.empty()) { fail(early_err); return; }   // DropFile removes an expired diag bundle on return
    // Keep the stream visible through the final response and close, including error exits.
    StreamRegistration registration{reg_mu_, streams_, playing_, t, stream_id};
    release_unauth();
#ifdef _WIN32
    platform::AwakeGuard awake;
#endif
    auto dev = core_.auth.device(t.device_id);
    if (!dev || dev->revoked_at) { if (t.kind == "diag") fileops::unlink(t.path.c_str()); fail("revoked"); return; }
    if (t.kind == "diag") {   // admin.diag.export (PROTOCOL.md §5.3): the bundle, then stream.end; the file is removed
        auto b = read_file_bounded(t.path, 64u << 20);
        fileops::unlink(t.path.c_str());
        if (!b) { fail("io_error"); return; }
        conn->set_timeouts(30000, 30000);
        send_json(ws, {{"type", "stream.start"}, {"ticket_id", t.ticket_id}, {"kind", "diag"}, {"content_type", "application/gzip"},
                       {"total_bytes", int64_t(b->size())}});
        int64_t sent = 0;
        std::string reason = "complete";
        for (size_t off = 0; off < b->size(); off += 65536) {
            size_t n = std::min<size_t>(65536, b->size() - off);
            if (*cancel || !ws.send_binary(b->data() + off, n)) { reason = conn->aborted() ? "revoked_or_closed" : "cancelled"; break; }
            sent += int64_t(n);
        }
        log::info("diag_sent", {{"bytes", sent}, {"reason", reason}});
        if (!conn->aborted()) { send_json(ws, {{"type", "stream.end"}, {"bytes", sent}, {"reason", reason}}); ws.send_close(1000); }
        return;
    }
    auto track = core_.library->track(t.track_id);
    if (!track || track->status == "missing") { fail("not_found"); return; }
    auto root = core_.library->root_path(track->root_id);
    if (!root || track->status != "online") { fail("offline"); return; }
    std::string abs = *root + "/" + track->rel_path;
    if (!file_matches_index(abs, *track)) { core_.scanner->request_scan(ScanTrigger::Automatic); fail("changed"); return; }
    conn->set_timeouts(30000, 30000);
    int64_t bytes = 0;
    std::string reason;
    Sink sink = on_first_audio([&](const uint8_t* p, size_t n) {
        return !*cancel && ws.send_binary(p, n);
    }, [&] {
        std::lock_guard<std::mutex> g(reg_mu_);
        if (!*cancel && !conn->aborted())
            playing_[t.device_id] = make_playing_track(track->title, track->artist, abs,
                                                        track->duration_ms, stream_id, mono_ms());
    });
    log::info("stream_start", {{"track", t.track_id}, {"tier", t.effective_tier}, {"start_ms", t.start_ms}});
    OriginalPlan plan;
    if (!t.transcode) {
        std::string code;
        if (!plan_original(abs, *track, t.start_ms, plan, code)) { fail(code); return; }
        TierDecision d = decide_tier(*track, t.tier, t.platform, t.start_ms);
        json start = {{"type", "stream.start"}, {"ticket_id", t.ticket_id}, {"effective_tier", "original"}, {"codec_info", d.codec_info},
                      {"header_bytes", plan.header_bytes}, {"start_byte", plan.start_byte}, {"end_byte", plan.end_byte}, {"total_bytes", plan.total_bytes},
                      {"actual_start_ms", plan.actual_start_ms}, {"seek_exact", plan.exact}};
        if (plan.actual_start_frame >= 0) start["actual_start_frame"] = plan.actual_start_frame;
        if (!send_json(ws, start)) return;
    } else {
        TierDecision d = decide_tier(*track, t.tier, t.platform, t.start_ms);
        json start = {{"type", "stream.start"}, {"ticket_id", t.ticket_id}, {"effective_tier", t.effective_tier}, {"codec_info", d.codec_info},
                      {"header_bytes", 0}, {"start_byte", 0}, {"end_byte", nullptr}, {"total_bytes", nullptr}, {"actual_start_ms", t.start_ms}, {"seek_exact", true}};
        if (!send_json(ws, start)) return;
    }
    if (!t.transcode) reason = stream_original(abs, plan, *cancel, sink, bytes);
    else reason = stream_opus(abs, *track, t.effective_tier == "opus-256" ? 256000 : 128000, t.start_ms, *cancel, sink, bytes);
    if (*cancel && reason != "complete") reason = conn->aborted() ? "revoked_or_closed" : "cancelled";
    if (reason == "changed") core_.scanner->request_scan(ScanTrigger::Automatic);
    log::info("stream_end", {{"track", t.track_id}, {"bytes", bytes}, {"reason", reason}});
    if (!conn->aborted()) {
        send_json(ws, {{"type", "stream.end"}, {"bytes", bytes}, {"reason", reason}});
        ws.send_close(1000);
    }
}

} // namespace fidenne
