// SPDX-License-Identifier: GPL-3.0-only
// Approval + SAS requests (PROTOCOL.md §7.3, pair.approve.1). C-05.
#pragma once
#include "admin_rpc.hpp"
#include "authdb.hpp"
#include "common/util.hpp"
#include "json.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

namespace fidenne {

struct ApprovalOutcome {
    enum Kind { None, Pending, Approved, Denied, Expired, Gone } kind = None;
    std::string device_id, token;
    Role role = Role::Listener;
    std::string server_proof;
};

// PROTOCOL.md §7.3 / pairing_vectors.json formulas. Shared by ApprovalBook and the vectors test.
Bytes pair_commit(const Bytes& device_nonce);
Bytes pair_sas_key(const Bytes& exporter, const std::string& core_id, const Bytes& device_pub_der,
                   const Bytes& device_nonce, const Bytes& core_nonce);
std::string pair_sas(const Bytes& sas_key);
Bytes pair_reveal_msg(const Bytes& exporter, const std::string& core_id, const Bytes& device_nonce);
Bytes pair_server_proof(const Bytes& sas_key, const Bytes& exporter, const std::string& core_id,
                        const std::string& device_id);

class ApprovalBook : public PairingRequests {
public:
    struct Env {
        AuthDb* auth = nullptr;
        std::string core_id;
        bool owner_if_first = true;                                     // false on an app host
        std::function<void(const json&)> pairing_event;                 // Server::publish_event(pairing, ...)
        std::function<void(const std::string&)> device_paired;          // devices/paired
        std::function<void(const std::string&)> drop_device;            // revoke a row whose device has gone: Server::revoke_device
        std::function<int64_t()> now = [] { return mono_ms(); };
    };
    explicit ApprovalBook(Env e);
    ~ApprovalBook() override;

    // "" with data = {request_id, core_nonce, expires_in_sec}; or rate_limited | busy.
    std::string request(uint64_t conn, const std::string& source, const std::string& peer_class, const Bytes& spki, const Bytes& commit,
                        const std::string& name, const std::string& platform, json& data);
    // "" = in front of the admins now; or not_found | unauthenticated (the request is dropped).
    std::string reveal(uint64_t conn, const std::string& request_id, const Bytes& nonce, const Bytes& sig, const Bytes& exporter);
    bool has(uint64_t conn);
    ApprovalOutcome take_outcome(uint64_t conn);    // Pending while nothing is decided; every other kind is handed out once
    void gone(uint64_t conn);                       // the connection ended
    void undelivered(uint64_t conn);                // the final reply could not be written
    void tick();                                    // expiry and reveal time; called by Server::tick
    bool has_pending();                             // any request still in the book (needs ticking)
    std::vector<PendingRequest> list() override;
    std::string approve(const std::string& request_id, Role role, std::string& device_id) override;   // "" | not_found | busy
    std::string deny(const std::string& request_id) override;

private:
    friend class Server;
    friend struct IdleReservationTest;
    // Request/result maps alone miss callbacks and compensation after unlocking.
    // This lease lives until the last such callback returns, including on error.
    class Activity {
    public:
        explicit Activity(ApprovalBook& book) : book_(book) {
            std::lock_guard<std::mutex> lock(book_.mu_);
            ++book_.active_;
        }
        ~Activity() {
            std::lock_guard<std::mutex> lock(book_.mu_);
            --book_.active_;
        }
        Activity(const Activity&) = delete;
        Activity& operator=(const Activity&) = delete;
    private:
        ApprovalBook& book_;
    };
    unsigned active_ = 0;
    bool sealed_ = false;
    struct Request {
        enum State { Asked, Shown, Approving } state = Asked;
        uint64_t conn = 0;
        std::string source, peer_class, name, platform;
        Bytes spki, commit, core_nonce;
        int64_t created_ms = 0, asked_ms = 0;
        std::string sas;
        Bytes sas_key, exporter;
        bool conn_gone = false;
    };
    struct Source {
        std::vector<int64_t> req_ms;
        int64_t denied_until = 0;
    };

    static void wipe_request(Request& r);
    void put_outcome(uint64_t conn, ApprovalOutcome o);
    void prune_sources_locked(int64_t now);
    int64_t now_ms() const;
    void emit_pairing(const json& j);
    void emit_device_paired(const std::string& device_id);
    void emit_drop_device(const std::string& device_id);

    Env e_;
    std::mutex mu_;
    std::map<std::string, Request> reqs_;
    std::map<std::string, Source> sources_;
    std::map<uint64_t, ApprovalOutcome> outcomes_;
    std::deque<uint64_t> recent_gone_;   // bounded notification for an approve/gone race
    std::map<uint64_t, std::string> delivered_approved_;   // Approved outcome handed out, until undelivered/gone
};

} // namespace fidenne
