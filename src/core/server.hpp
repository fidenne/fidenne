// SPDX-License-Identifier: GPL-3.0-only
// Listener manager, control/media sessions, pairing, auth, tickets, revoke (see listener.cpp, pairing.cpp, session.cpp).
#pragma once
#include "net/socket.hpp"
#include "core.hpp"
#include "approval.hpp"
#include "claim.hpp"
#include "supervisor_stop.hpp"
#include "events.hpp"
#include "net/http_status.hpp"
#include "net/iface.hpp"
#include "net/tls.hpp"
#include "net/wake.hpp"
#include "net/ws.hpp"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace fidenne {

struct Session {
    uint64_t sid = 0;
    std::string device_id;
    int64_t session_gen = 0;
    Role role = Role::None;   // at login; the dispatcher re-reads the row per request (C-03)
    TlsConn* conn = nullptr;
    std::atomic<bool> closed{false};
    double tokens = 20, ticket_tokens = 2;
    int64_t last_refill_ms = 0;
    SessionEvents events;
};

struct Ticket {
    std::string ticket_id, device_id, track_id, tier, effective_tier, platform;
    uint64_t sid = 0;
    int64_t session_gen = 0, start_ms = 0, expires_ms = 0;
    bool transcode = false;
    std::string kind = "track";   // track | diag (admin.diag.export, C-03)
    std::string path;             // diag: the bundle file, removed once sent
};

struct ActiveStream {
    std::string ticket_id, device_id;
    uint64_t sid = 0;
    TlsConn* conn = nullptr;
    std::shared_ptr<std::atomic<bool>> cancel;
    bool transcode = false;
    bool diag = false;
};

// Last track a device started playing (local admin socket only; never over the network).
struct PlayingTrack {
    std::string title;
    std::string artist;
    std::string path;      // absolute path (*root + / + track->rel_path) or rel_path if root missing
    int64_t started_ms = 0;
    int64_t expires_ms = 0; // 0 when duration_ms <= 0 (lasts until stream ends)
    uint64_t stream_id = 0; // internal: identifies the stream that started it
};

// Pure rules for Server::playing_ (the caller holds Server::reg_mu_).
PlayingTrack make_playing_track(const std::string& title, const std::string& artist,
                                const std::string& path, int64_t duration_ms,
                                uint64_t stream_id, int64_t now_ms);
bool playing_expired(const PlayingTrack& p, int64_t now_ms);
void playing_stream_ended(std::map<std::string, PlayingTrack>& playing,
                          const std::string& device_id, uint64_t stream_id);
void playing_device_gone(std::map<std::string, PlayingTrack>& playing, const std::string& device_id);
std::map<std::string, json> playing_json(std::map<std::string, PlayingTrack>& playing, int64_t now_ms);

class Server {
public:
    explicit Server(Core& core);
    ~Server();
    // LAN status page (C-07). Default is off (TLS only). Safe to call while running (admin.settings, C-03).
    void set_status_page(StatusPageOptions o) { std::lock_guard<std::mutex> g(status_mu_); status_opts_ = std::move(o); }
    bool start();
    // Stops listening, aborts every connection and waits for their threads.
    // Returns false when a thread is still running after the wait (for example
    // a read blocked on a hung NAS mount); the caller must then not destroy
    // shared state and should exit the process directly.
    bool stop();
    // The local admin loop is serial. A committed supervisor stop accepts no more commands.
    bool local_admin_open() {
        std::lock_guard<std::mutex> lock(reg_mu_);
        return !idle_exit_.closed;
    }
    json status_json();
    // Pairing window from the admin socket (CLI `pair`: 120 s, new device = admin unless role says otherwise).
    json open_pairing(std::string& code_out, std::string& err, Role role = Role::Admin);
    json pairing_status();
    // Add-device window (PROTOCOL.md §7.2): replaces an open one. "" | pairing_locked | serve_disabled.
    std::string open_pairing_window(int ttl_sec, Role role, std::string& code_out);
    bool close_pairing();   // true when a window was open
    // Claim window (PROTOCOL.md §7.1): "" | serve_disabled. Never returns the code.
    std::string open_claim(bool from_file);
    int claim_expires_in_sec();
    // Approval requests (pair.request / pair.reveal) for the admin RPC.
    ApprovalBook& approvals() { return *approvals_; }
    // Revokes (never the owner) and closes the device's sockets, also when the write failed.
    DbResult revoke_device(const std::string& device_id);
    // PROTOCOL §6. Any thread. Never blocks on a client: it only queues in each session.
    void publish_event(const std::string& topic, const json& data);
    bool event_wanted(const std::string& topic);
    // True while the main loop has time-sensitive work: a health subscriber, an open add/claim window
    // (waiting for tick to expire or print it) or pending approval requests (expiry, reveal timeout).
    bool needs_fast_tick();
    // The device lost admin rights: its sessions stop getting devices / pairing.
    void restrict_events(const std::string& device_id);
    // Main loop, once a second: an add window whose time is over is closed and announced.
    void tick();
    // Aborts every control and media socket of a device; returns how many (C-03).
    int close_device(const std::string& device_id);
    int device_sockets(const std::string& device_id);
    std::set<std::string> online_devices();
    // device_id -> lan | tailscale | other for each online device (a device on several classes: lan first).
    std::map<std::string, std::string> online_device_classes();
    // (address, class) of each open listener.
    std::vector<std::pair<std::string, std::string>> bindings();
    // device_id -> {title, artist, path} for tracks currently playing (unexpired), local socket only.
    std::map<std::string, json> playing_devices();
    // Whether a non-diag stream for device_id fits the per-device cap (`max_devices <= 0` = unlimited).
    // `active` pairs are (device_id, is_diag). An already streaming device may always start another.
    static bool can_start_device_stream(const std::vector<std::pair<std::string, bool>>& active,
                                        const std::string& device_id, int max_devices);
    // Re-reads the bind mode and addresses on the next listener loop turn (admin.settings bind_mode).
    void rebind_now() { rebind_ = true; wake_.wake(); }
    // Removes a diag ticket's bundle file; call wherever a ticket is erased (C-03 review L3).
    static void drop_ticket_file(const Ticket& t);
    // lan | tailscale | other of one connection (PROTOCOL.md §7.4).
    std::string peer_class(const TlsConn& c);
    // True when the connection arrived on a Tailscale-class listener (self_lockout, C-03).
    bool on_tailscale_listener(const TlsConn& c);
    // Media-plane ticket for a diagnostic bundle (kind=diag). The limits are checked before make_bundle
    // (which writes the bundle and returns its path) runs. "" | busy | busy_stream.
    std::string issue_diag_ticket(const std::string& device_id, uint64_t sid, int64_t gen,
                                  const std::function<std::string()>& make_bundle, json& data);
    int active_streams();
    int active_transcodes();
    int active_sessions();
    // LAN-class addresses with an open listener (the class pairing uses); DNS-SD answers only on
    // their interfaces, never on Tailscale ones (C-06).
    std::vector<std::string> bound_ips() {
        std::lock_guard<std::mutex> g(bind_mu_);
        std::vector<std::string> v;
        for (auto& kv : listeners_) {
            auto c = listener_class_.find(kv.first);
            if (c != listener_class_.end() && c->second == "lan") v.push_back(kv.first);
        }
        return v;
    }

private:
    friend class ControlHandler;
#ifdef _WIN32
    friend class AdminServer;
#endif
    void listener_loop();
    void refresh_bindings();
    void handle_conn(Socket fd);
    void handle_status_conn(Socket fd, int64_t deadline_ms);
    StatusDoc status_doc();         // cached (StatusDocCache)
    StatusDoc build_status_doc();   // reads the library under its mutex
    void control_session(std::unique_ptr<TlsConn> conn, const std::function<void()>& release_unauth);
    void media_session(std::unique_ptr<TlsConn> conn, const std::function<void()>& release_unauth);
    void end_session(const std::shared_ptr<Session>& s);
    std::vector<std::shared_ptr<Session>> event_sessions();   // the open ones; reg_mu_ released on return
    bool take_window();   // caller holds pair_mu_; true once per window, whoever ends it announces it
    bool try_pair(TlsConn& c, const json& args, const Bytes& exporter, json& data, std::string& code);
    bool try_auth(TlsConn& c, const json& args, const Bytes& nonce, const Bytes& exporter, std::shared_ptr<Session>& out, std::string& code);
    void cancel_ticket_or_stream(const std::string& ticket_id, const std::string& device_id, bool& found);
    std::string conn_class_locked(const std::string& local_ip, const std::string& peer_ip) const;   // caller holds bind_mu_

    Core& core_;
    TlsServer tls_;
    std::unique_ptr<ApprovalBook> approvals_;
    std::atomic<uint64_t> next_conn_{1};
    std::atomic<bool> claimed_cache_{false};   // avoids auth.db in hello
    std::atomic<bool> stop_{false};
    std::atomic<bool> rebind_{false};
    WakeChannel wake_;
    std::thread listener_;
    std::mutex bind_mu_;
    std::map<std::string, Socket> listeners_;   // ip -> fd
    std::map<std::string, std::string> listener_class_;
    std::atomic<int> unauth_{0};
    std::atomic<int> conn_threads_{0};
    std::mutex status_mu_;
    StatusPageOptions status_opts_;
    bool status_enabled() { std::lock_guard<std::mutex> g(status_mu_); return status_opts_.enabled; }
    StatusRateLimiter status_rl_;
    StatusDocCache status_cache_;

    DevicePresence presence_;   // outermost, only for registration/removal and enqueue
    // One-way reservation only. A future local caller must signal after return.
    friend struct IdleReservationTest;
    struct Admission {
        std::atomic<int>& workers;
        std::atomic<int>& unauth;
        int& reserved;
        const std::map<uint64_t, std::shared_ptr<Session>>& sessions;
        const std::map<TlsConn*, bool>& handshakes;
        bool stopping;
        bool pairing_and_approval_clear = false;
    };
    Admission admission_locked() {
        return {conn_threads_, unauth_, auth_reserved_, sessions_, unauth_conns_, stop_.load()};
    }
    struct IdleReservation {
        bool closed = false;
        enum class Connection { Accepted, Limit, Denied };
        Connection admit_connection_locked(Admission a) const;
        bool reserve_auth_locked(Admission a, int limit) const;
        bool finish_auth_locked(Admission a) const;
        // Keep the lock through insertion, but never through a rate-limit response.
        static bool unlock_if_ticket_limit(std::unique_lock<std::mutex>& lock,
                                           const std::map<std::string, Ticket>& tickets) {
            if (tickets.size() < 64) return false;
            lock.unlock();
            return true;
        }
        detail::IdleReservation try_close_locked(Admission a, int64_t now, const std::map<uint64_t, ActiveStream>& streams,
                              const std::map<std::string, Ticket>& tickets, bool diag_pending,
                              const std::map<std::string, PlayingTrack>& playing, const std::function<bool()>& recheck);
        static detail::IdleReservation with_pairing_guard(
            std::mutex& turn, std::mutex& pair, const std::string& code, const ClaimWindow& claim,
            ApprovalBook& book, const std::function<detail::IdleReservation(bool)>& decide);
    };
    // Private and unregistered until the supervisor contract has a trusted caller.
    detail::IdleReservation reserve_idle_exit(const std::function<bool()>& recheck);
    struct StreamRegistration {
        std::mutex& mu;
        std::map<uint64_t, ActiveStream>& streams;
        std::map<std::string, PlayingTrack>& playing;
        const Ticket& ticket;
        uint64_t id;
        ~StreamRegistration();
    };
    std::mutex reg_mu_;
    IdleReservation idle_exit_;   // guarded by reg_mu_
    uint64_t next_sid_ = 1;
    std::map<uint64_t, std::shared_ptr<Session>> sessions_;
    std::map<std::string, Ticket> tickets_;            // sha256(ticket) hex -> ticket
    std::map<uint64_t, ActiveStream> streams_;
    uint64_t next_stream_ = 1;
    std::map<std::string, PlayingTrack> playing_;   // guarded by reg_mu_; local socket devices.list only
    std::map<TlsConn*, bool> unauth_conns_;
    int auth_reserved_ = 0;   // logins past the session-limit check, not yet registered (reg_mu_)
    bool diag_pending_ = false;   // a diag bundle is being built (reg_mu_)

    // One at a time: a whole pairing attempt, opening or closing the window, with their auth.db writes (up to 5 s when
    // auth.db is locked). Taken before pair_mu_, which only guards the fields below and is never held during a database
    // call: every hello needs it.
    std::mutex pair_turn_mu_;
    std::mutex pair_mu_;
    std::string pair_code_;
    std::string pair_last_code_, pair_old_code_;   // the last code shown, and the one of the window before it
    int64_t pair_expires_ms_ = 0;
    Role pair_role_ = Role::Admin;   // role of the device that pairs through the open window
    int add_fails_ = 0;
    int64_t add_locked_until_ms_ = 0;
    ClaimWindow claim_;
    bool claim_was_recovery_ = false;
    int64_t claim_print_ms_ = 0;
    int64_t claim_opened_ms_ = 0;
};

// JSON helpers shared by control + admin.
bool json_depth_ok(const std::string& s, int max_depth);

} // namespace fidenne
