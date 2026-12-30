// SPDX-License-Identifier: GPL-3.0-only
#include "control.hpp"
#include "admin_rpc.hpp"
#include "media.hpp"
#include "settings.hpp"
#include "common/log.hpp"
#include "common/util.hpp"
#include "platform/power.hpp"
#include "platform/signal.hpp"

namespace fidenne {

namespace {

enum class T { Str, Int };
struct Arg { const char* name; T type; bool required; };
struct Cmd { const char* name; std::vector<Arg> args; bool ticket_rate; };

const std::vector<Cmd>& commands() {
    static const std::vector<Cmd> c = {
        {"core.info", {}, false},
        {"core.health", {}, false},
        {"library.browse", {{"section", T::Str, true}, {"id", T::Str, false}, {"cursor", T::Str, false}, {"limit", T::Int, false}}, false},
        {"library.search", {{"q", T::Str, true}, {"limit", T::Int, false}}, false},
        {"library.track_meta", {{"track_id", T::Str, true}, {"client_platform", T::Str, true}}, false},
        {"library.artwork", {{"artwork_hash", T::Str, true}, {"size", T::Str, true}}, false},
        {"stream.request_ticket", {{"track_id", T::Str, true}, {"tier", T::Str, true}, {"start_ms", T::Int, false},
                                   {"client_platform", T::Str, true}, {"replaces_ticket", T::Str, false}}, true},
        {"stream.cancel", {{"ticket_id", T::Str, true}}, false},
        {"playlist.list", {{"cursor", T::Str, false}, {"limit", T::Int, false}}, false},
        {"playlist.create", {{"name", T::Str, true}}, false},
        {"playlist.mutate", {{"playlist_id", T::Str, true}, {"op", T::Str, true}, {"track_id", T::Str, false}, {"pos", T::Int, false}}, false},
        {"download.request_ticket", {{"track_id", T::Str, false}, {"tier", T::Str, false}}, true},
        {"library.changes_since", {{"since_seq", T::Int, false}, {"limit", T::Int, false}}, false},
    };
    return c;
}

bool check_args(const Cmd& c, const json& args) {
    for (auto& [k, v] : args.items()) {
        const Arg* a = nullptr;
        for (auto& x : c.args) if (k == x.name) a = &x;
        if (!a) return false;   // unknown argument
        if (a->type == T::Str && (!v.is_string() || v.get<std::string>().size() > 512)) return false;
        if (a->type == T::Int && !v.is_number_integer()) return false;
    }
    for (auto& x : c.args) if (x.required && !args.contains(x.name)) return false;
    return true;
}

std::string S(const json& a, const char* k) { return a.contains(k) ? a[k].get<std::string>() : std::string(); }
int64_t I(const json& a, const char* k, int64_t d) { return a.contains(k) ? a[k].get<int64_t>() : d; }

bool is_hex64(const std::string& s) {
    if (s.size() != 64) return false;
    for (char c : s) if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}

} // namespace

void ControlHandler::reply_ok(WsConn& ws, const json& id, const json& data, const char* result) {
    ws.send_text(json({{"id", id}, {"result", result}, {"data", data}}).dump(-1, ' ', false, json::error_handler_t::replace));
}
void ControlHandler::reply_refused(WsConn& ws, const json& id, const std::string& code) {
    ws.send_text(json({{"id", id}, {"result", "refused"}, {"code", code}}).dump());
}

void ControlHandler::handle(Session& s, WsConn& ws, const json& id, const std::string& cmd, const json& args) {
    // rate limits: 20 req/s per session, 2 ticket req/s (spec 5.3)
    int64_t now = mono_ms();
    double dt = double(now - s.last_refill_ms) / 1000.0;
    s.last_refill_ms = now;
    s.tokens = std::min(20.0, s.tokens + dt * 20.0);
    s.ticket_tokens = std::min(2.0, s.ticket_tokens + dt * 2.0);
    if (s.tokens < 1.0) { reply_refused(ws, id, "rate_limited"); return; }
    s.tokens -= 1.0;

    // Dispatch table: the v1 words above, then the admin.1 words (admin_rpc.cpp, C-03). The
    // checks run in the PROTOCOL.md §5.2 order: unknown_command -> bad_request -> ticket rate
    // -> revoked -> forbidden (inside AdminRpc::handle) -> word-specific.
    const Cmd* c = nullptr;
    for (auto& x : commands()) if (cmd == x.name) c = &x;
    bool admin_word = !c && core_.admin_rpc && AdminRpc::knows(cmd);
    bool subscribe = cmd == "events.subscribe";
    bool event_word = subscribe || cmd == "events.unsubscribe";
    if (!c && !admin_word && !event_word) { reply_refused(ws, id, "unknown_command"); return; }
    bool valid = event_word ? SessionEvents::valid(subscribe, args)
                            : c ? check_args(*c, args) : AdminRpc::args_ok(cmd, args);
    if (!valid) { reply_refused(ws, id, "bad_request"); return; }
    if (c ? c->ticket_rate : cmd == "admin.diag.export") {
        if (s.ticket_tokens < 1.0) { reply_refused(ws, id, "rate_limited"); return; }
        s.ticket_tokens -= 1.0;
    }
    auto dev = core_.auth.device(s.device_id);
    if (!dev || dev->revoked_at) { reply_refused(ws, id, "revoked"); s.closed = true; return; }
    if (event_word) {
        bool had_scan = s.events.wants("scan");
        // A demotion writes the database, then restricts open sessions.
        // Recheck after subscribing so a concurrent demotion cannot be missed.
        if (!s.events.change_checked(subscribe, args, dev->role == Role::Admin || dev->role == Role::Owner, [&] {
            auto now_dev = core_.auth.device(s.device_id);
            return now_dev && !now_dev->revoked_at && (now_dev->role == Role::Admin || now_dev->role == Role::Owner);
        })) {
            reply_refused(ws, id, "forbidden");
            return;
        }
        if (!had_scan && s.events.wants("scan")) s.events.sample(core_.scanner->progress());
        if (s.events.wants("health")) platform::wake_wait();   // main loop publishes health every second
        reply_ok(ws, id, {{"topics", s.events.topics()}});
        return;
    }
    if (admin_word) {
        Caller caller;
        caller.device_id = s.device_id;
        caller.role = dev->role;   // read per request: a role change applies to open sessions at once
        caller.sid = s.sid;
        caller.session_gen = s.session_gen;
        caller.over_tailscale = s.conn && srv_.on_tailscale_listener(*s.conn);
        AdminReply r = core_.admin_rpc->handle(caller, cmd, args);
        if (r.result == "refused") reply_refused(ws, id, r.code);
        else reply_ok(ws, id, r.data, r.result == "accepted" ? "accepted" : "ok");
        if (r.close_caller_after) srv_.close_device(s.device_id);   // device.forget / self revoke: reply first
        return;
    }

    std::string code;
    if (cmd == "core.info") {
        json cmds = json::array();
        for (auto& x : commands()) cmds.push_back(x.name);
        // v1.1 keys (PROTOCOL.md §8.4): features, role, name. v1 clients ignore them.
        reply_ok(ws, id, {{"core_id", core_.core_id}, {"host_type", core_.cfg.host_type}, {"protocol_ver", kProtocolControl},
                          {"stream_protocol_ver", kProtocolStream}, {"version", kVersion},
                          {"capabilities", {{"tiers", {"original", "opus-256", "opus-128"}}, {"commands", cmds},
                                            {"original_seek", {"flac", "wav", "aiff", "mp3"}}, {"max_message_bytes", 65536},
                                            {"artwork_max_bytes", 2 * 1024 * 1024}}},
                          {"features", features_json()}, {"role", role_name(dev->role)},
                          {"name", core_.settings ? core_.settings->effective().name : std::string("FIDENNE Core")}});
    } else if (cmd == "core.health") {
        json h = core_.library->health_summary();
        h["db"] = core_.health.library_db_outcome;
        h["active_streams"] = srv_.active_streams();
        h["active_transcodes"] = srv_.active_transcodes();
        h["max_streams"] = core_.live.streams();
        h["max_transcodes"] = core_.live.transcodes();
        h["uptime_sec"] = (now_unix_ms() - core_.health.started_ms) / 1000;
        h["disk_warning"] = bool(core_.health.disk_warning);
        h["scanning"] = core_.scanner->scanning();
        reply_ok(ws, id, h);
    } else if (cmd == "library.browse") {
        auto r = core_.library->browse(S(args, "section"), S(args, "id"), S(args, "cursor"), int(I(args, "limit", 50)), code);
        if (r) reply_ok(ws, id, *r); else reply_refused(ws, id, code);
    } else if (cmd == "library.search") {
        auto r = core_.library->search(S(args, "q"), int(I(args, "limit", 20)), code);
        if (r) reply_ok(ws, id, *r); else reply_refused(ws, id, code);
    } else if (cmd == "library.track_meta") {
        std::string plat = S(args, "client_platform");
        if (!valid_platform(plat)) { reply_refused(ws, id, "bad_request"); return; }
        auto t = core_.library->track(S(args, "track_id"));
        if (!t) { reply_refused(ws, id, "not_found"); return; }
        if (t->status == "offline") { reply_refused(ws, id, "offline"); return; }
        json j = core_.library->track_json(*t);
        j["tiers"] = tiers_json(*t, plat);
        std::string er = engine_refusal(*t);
        j["engine_refusal"] = er.empty() ? json(nullptr) : json(er);
        if (t->status == "corrupt") j["engine_refusal"] = "corrupt";
        reply_ok(ws, id, j);
    } else if (cmd == "library.artwork") {
        std::string hash = S(args, "artwork_hash"), size = S(args, "size");
        if (!is_hex64(hash) || (size != "thumb_256" && size != "full_1024")) { reply_refused(ws, id, "bad_request"); return; }
        if (core_.lib_db.restricted() && !core_.library->artwork(hash)) {
            reply_refused(ws, id, "not_found"); return;
        }
        auto img = core_.art->read(hash, size);
        if (!img && core_.library->artwork(hash) && core_.scanner->regenerate_artwork(hash)) img = core_.art->read(hash, size);
        if (!img) { reply_refused(ws, id, "not_found"); return; }
        if (img->size() > 2u * 1024 * 1024) { reply_refused(ws, id, "too_large"); return; }
        reply_ok(ws, id, {{"mime", "image/jpeg"}, {"size", size}, {"bytes", img->size()}, {"binary_follows", true}});
        ws.send_binary(img->data(), img->size());
    } else if (cmd == "stream.request_ticket") {
        std::string tier = S(args, "tier"), plat = S(args, "client_platform");
        int64_t start_ms = I(args, "start_ms", 0);
        if (!valid_tier(tier) || !valid_platform(plat) || start_ms < 0) { reply_refused(ws, id, "bad_request"); return; }
        if (args.contains("replaces_ticket")) { bool f; srv_.cancel_ticket_or_stream(S(args, "replaces_ticket"), s.device_id, f); }
        auto t = core_.library->track(S(args, "track_id"));
        if (!t) { reply_refused(ws, id, "not_found"); return; }
        if (t->status == "online") {
            auto root = core_.library->root_path(t->root_id);
            if (!root) { reply_refused(ws, id, "offline"); return; }
            if (!file_matches_index(*root + "/" + t->rel_path, *t)) {
                core_.scanner->request_scan(ScanTrigger::Automatic);   // pick up the new version
                reply_refused(ws, id, "changed");
                return;
            }
        }
        TierDecision d = decide_tier(*t, tier, plat, start_ms);
        if (!d.accepted) { reply_refused(ws, id, d.code); return; }
        if (!platform::power_policy().allows_stream(d.transcode) ||
            (d.transcode && srv_.active_transcodes() >= core_.live.transcodes())) { reply_refused(ws, id, "busy_transcode"); return; }
        if (srv_.active_streams() >= core_.live.streams()) { reply_refused(ws, id, "busy_stream"); return; }
        Bytes tb = random_bytes(32), ib = random_bytes(10);
        std::string ticket = base64url(tb.data(), tb.size());
        Ticket tk;
        tk.ticket_id = base32_crockford(ib.data(), ib.size(), true);
        tk.device_id = s.device_id; tk.sid = s.sid; tk.session_gen = s.session_gen;
        tk.track_id = t->track_id; tk.tier = tier; tk.effective_tier = d.effective_tier; tk.platform = plat;
        tk.start_ms = start_ms; tk.expires_ms = mono_ms() + 30000; tk.transcode = d.transcode;
        {
            std::unique_lock<std::mutex> g(srv_.reg_mu_);
            if (srv_.idle_exit_.closed) {
                g.unlock();
                reply_refused(ws, id, "busy_stream");
                return;
            }
            for (auto it = srv_.tickets_.begin(); it != srv_.tickets_.end();) {
                if (mono_ms() > it->second.expires_ms) { Server::drop_ticket_file(it->second); it = srv_.tickets_.erase(it); } else ++it;
            }
            if (Server::IdleReservation::unlock_if_ticket_limit(g, srv_.tickets_)) {
                reply_refused(ws, id, "rate_limited");
                return;
            }
            srv_.tickets_[to_hex(sha256(ticket))] = tk;
        }
        reply_ok(ws, id, {{"stream_ticket", ticket}, {"ticket_id", tk.ticket_id}, {"effective_tier", d.effective_tier},
                          {"codec_info", d.codec_info}, {"expires_in_sec", 30}, {"stream_path", "/stream"}}, "accepted");
    } else if (cmd == "stream.cancel") {
        bool found = false;
        srv_.cancel_ticket_or_stream(S(args, "ticket_id"), s.device_id, found);
        if (found) reply_ok(ws, id, json::object()); else reply_refused(ws, id, "not_found");
    } else if (cmd == "playlist.list") {
        auto r = core_.library->playlist_list(S(args, "cursor"), int(I(args, "limit", 50)), code);
        if (r) reply_ok(ws, id, *r); else reply_refused(ws, id, code);
    } else if (cmd == "playlist.create") {
        auto r = core_.library->playlist_create(S(args, "name"), code);
        if (r) reply_ok(ws, id, {{"playlist_id", *r}}); else reply_refused(ws, id, code);
    } else if (cmd == "playlist.mutate") {
        if (core_.library->playlist_mutate(S(args, "playlist_id"), S(args, "op"), S(args, "track_id"), I(args, "pos", -1), code))
            reply_ok(ws, id, json::object());
        else reply_refused(ws, id, code);
    } else {
        reply_refused(ws, id, "unsupported");   // P1 reserved commands
    }
}

} // namespace fidenne
