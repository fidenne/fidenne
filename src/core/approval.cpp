// SPDX-License-Identifier: GPL-3.0-only
// Approval requests + SAS (PROTOCOL.md §7.3). C-05.
#include "approval.hpp"
#include "common/util.hpp"
#include "net/tls.hpp"
#include "platform/signal.hpp"

#include <algorithm>
#include <cstdio>
#include <initializer_list>
#include <openssl/crypto.h>
#include <utility>

namespace fidenne {

namespace {

constexpr int64_t kRevealMs = 10000;
constexpr int64_t kExpiryMs = 120000;
constexpr int64_t kWindowMs = 600000;
constexpr size_t kMaxSources = 1024;
constexpr size_t kMaxPerSource = 6;
constexpr size_t kMaxOpen = 3;

Bytes cat(std::initializer_list<std::pair<const void*, size_t>> parts) {
    size_t total = 0;
    for (auto& p : parts) total += p.second;
    Bytes out;
    out.reserve(total);
    for (auto& p : parts) {
        const uint8_t* b = static_cast<const uint8_t*>(p.first);
        if (p.second && b) out.insert(out.end(), b, b + p.second);
    }
    return out;
}

void wipe(Bytes& b) {
    if (!b.empty()) {
        OPENSSL_cleanse(b.data(), b.size());
        b.clear();
    }
}

void wipe(std::string& s) {
    if (!s.empty()) {
        OPENSSL_cleanse(s.data(), s.size());
        s.clear();
    }
}

struct BytesWiper {
    Bytes* b;
    explicit BytesWiper(Bytes& x) : b(&x) {}
    ~BytesWiper() { if (b) wipe(*b); }
};

struct StringWiper {
    std::string* s;
    explicit StringWiper(std::string& x) : s(&x) {}
    ~StringWiper() { if (s) wipe(*s); }
};

ApprovalOutcome outcome_kind(ApprovalOutcome::Kind k) {
    ApprovalOutcome o;
    o.kind = k;
    return o;
}

int expiry_sec(int64_t created_ms, int64_t now) {
    int64_t rem = created_ms + kExpiryMs - now;
    if (rem <= 0) return 0;
    int64_t sec = (rem + 999) / 1000;
    if (sec > kExpiryMs / 1000) sec = kExpiryMs / 1000;
    return int(sec);
}

void run_later(std::vector<std::function<void()>>& later) {
    for (auto& f : later) if (f) f();
}

} // namespace

// ---------------------------------------------------------------- formulas (pairing_vectors.json)
Bytes pair_commit(const Bytes& device_nonce) {
    std::string label = "fidenne-sas-c1";
    Bytes msg = cat({{label.data(), label.size()}, {device_nonce.data(), device_nonce.size()}});
    Bytes out = sha256(msg.data(), msg.size());
    wipe(msg);
    return out;
}

Bytes pair_sas_key(const Bytes& exporter, const std::string& core_id, const Bytes& device_pub_der,
                   const Bytes& device_nonce, const Bytes& core_nonce) {
    std::string label = "fidenne-sas-v1";
    Bytes msg = cat({{label.data(), label.size()}, {core_id.data(), core_id.size()},
                     {device_pub_der.data(), device_pub_der.size()}, {device_nonce.data(), device_nonce.size()},
                     {core_nonce.data(), core_nonce.size()}});
    Bytes out = hmac_sha256(exporter, msg.data(), msg.size());
    wipe(msg);
    return out;
}

std::string pair_sas(const Bytes& sas_key) {
    uint64_t v = 0;
    for (size_t i = 0; i < 8; ++i) v = (v << 8) | (i < sas_key.size() ? uint64_t(sas_key[i]) : uint64_t(0));
    unsigned n = unsigned(v % 1000000ULL);
    char buf[8];
    std::snprintf(buf, sizeof buf, "%06u", n);
    return std::string(buf);
}

Bytes pair_reveal_msg(const Bytes& exporter, const std::string& core_id, const Bytes& device_nonce) {
    std::string label = "fidenne-pair-r1";
    return cat({{label.data(), label.size()}, {exporter.data(), exporter.size()}, {core_id.data(), core_id.size()},
                {device_nonce.data(), device_nonce.size()}});
}

Bytes pair_server_proof(const Bytes& sas_key, const Bytes& exporter, const std::string& core_id,
                        const std::string& device_id) {
    std::string label = "fidenne-pair-s2";
    Bytes msg = cat({{label.data(), label.size()}, {exporter.data(), exporter.size()}, {core_id.data(), core_id.size()},
                     {device_id.data(), device_id.size()}});
    Bytes out = hmac_sha256(sas_key, msg.data(), msg.size());
    wipe(msg);
    return out;
}

// ---------------------------------------------------------------- ApprovalBook
ApprovalBook::ApprovalBook(Env e) : e_(std::move(e)) {}

ApprovalBook::~ApprovalBook() {
    std::lock_guard<std::mutex> g(mu_);
    for (auto& kv : reqs_) wipe_request(kv.second);
    for (auto& kv : outcomes_) {
        wipe(kv.second.token);
        wipe(kv.second.server_proof);
    }
    reqs_.clear();
    outcomes_.clear();
}

void ApprovalBook::wipe_request(Request& r) {
    wipe(r.sas_key);
    wipe(r.exporter);
    wipe(r.core_nonce);
    wipe(r.commit);
    wipe(r.spki);
    wipe(r.sas);
}

void ApprovalBook::put_outcome(uint64_t conn, ApprovalOutcome o) {
    auto it = outcomes_.find(conn);
    if (it != outcomes_.end()) {
        wipe(it->second.token);
        wipe(it->second.server_proof);
        outcomes_.erase(it);
    }
    if (o.kind == ApprovalOutcome::Gone) {
        // Only an in-flight approve can still observe this after the connection exits.
        if (recent_gone_.size() >= kMaxOpen) recent_gone_.pop_front();
        recent_gone_.push_back(conn);
        return;
    }
    outcomes_[conn] = std::move(o);
}

void ApprovalBook::prune_sources_locked(int64_t now) {
    for (auto it = sources_.begin(); it != sources_.end();) {
        Source& s = it->second;
        s.req_ms.erase(std::remove_if(s.req_ms.begin(), s.req_ms.end(),
                                      [&](int64_t t) { return t <= now - kWindowMs; }),
                       s.req_ms.end());
        if (s.req_ms.empty() && s.denied_until <= now) it = sources_.erase(it);
        else ++it;
    }
}

int64_t ApprovalBook::now_ms() const { return e_.now ? e_.now() : mono_ms(); }

void ApprovalBook::emit_pairing(const json& j) { if (e_.pairing_event) e_.pairing_event(j); }
void ApprovalBook::emit_device_paired(const std::string& id) { if (e_.device_paired) e_.device_paired(id); }
void ApprovalBook::emit_drop_device(const std::string& id) { if (e_.drop_device) e_.drop_device(id); }

std::string ApprovalBook::request(uint64_t conn, const std::string& source, const std::string& peer_class,
                                  const Bytes& spki, const Bytes& commit, const std::string& name,
                                  const std::string& platform, json& data) {
    std::lock_guard<std::mutex> g(mu_);
    if (sealed_) return "busy";
    int64_t now = now_ms();
    prune_sources_locked(now);
    auto sit = sources_.find(source);
    if (sit != sources_.end()) {
        if (now < sit->second.denied_until) return "rate_limited";
        if (sit->second.req_ms.size() >= kMaxPerSource) return "rate_limited";
    }
    bool is_new = (sit == sources_.end());
    if (is_new && sources_.size() >= kMaxSources) return "busy";
    // Passed the rate check: this request counts, whatever follows.
    Source& src = sources_[source];
    src.req_ms.push_back(now);
    for (auto& kv : reqs_) {
        if (kv.second.conn == conn || kv.second.source == source) return "busy";
    }
    if (reqs_.size() >= kMaxOpen) return "busy";

    std::string id;
    for (;;) {
        Bytes r = random_bytes(17);
        id = base32_crockford(r.data(), r.size(), true).substr(0, 26);
        if (reqs_.find(id) == reqs_.end()) break;
    }
    Request r;
    r.state = Request::Asked;
    r.conn = conn;
    r.source = source;
    r.peer_class = peer_class;
    r.name = name;
    r.platform = platform;
    r.spki = spki;
    r.commit = commit;
    r.core_nonce = random_bytes(32);
    r.created_ms = now;
    r.asked_ms = now;

    data = json::object();
    data["request_id"] = id;
    data["core_nonce"] = base64url(r.core_nonce.data(), r.core_nonce.size());
    data["expires_in_sec"] = int64_t(kExpiryMs / 1000);
    reqs_.emplace(id, std::move(r));
    platform::wake_wait();   // main loop ticks the reveal timeout / expiry while a request is pending
    return "";
}

std::string ApprovalBook::reveal(uint64_t conn, const std::string& request_id, const Bytes& nonce,
                                 const Bytes& sig, const Bytes& exporter) {
    Activity activity(*this);
    std::vector<std::function<void()>> later;
    std::string result;
    {
        std::lock_guard<std::mutex> g(mu_);
        int64_t now = now_ms();
        auto it = reqs_.find(request_id);
        if (it == reqs_.end() || it->second.conn != conn) {
            result = "not_found";
        } else if (it->second.state != Request::Asked) {
            result = "busy";
        } else if (now - it->second.asked_ms > kRevealMs) {
            Request& r = it->second;
            wipe_request(r);
            reqs_.erase(it);
            later.push_back([this, request_id] {
                emit_pairing(json{{"change", "dropped"}, {"request_id", request_id}, {"reason", "reveal_timeout"}});
            });
            result = "not_found";
        } else {
            Request& r = it->second;
            Bytes expect_commit = pair_commit(nonce);
            bool commit_ok = r.commit.size() == 32 && expect_commit.size() == 32 &&
                             const_time_eq(expect_commit.data(), r.commit.data(), 32);
            wipe(expect_commit);
            bool sig_ok = false;
            if (commit_ok && nonce.size() == 32) {
                EVP_PKEY* pub = pkey_from_spki_der(r.spki);
                if (pub) {
                    Bytes msg = pair_reveal_msg(exporter, e_.core_id, nonce);
                    sig_ok = ecdsa_verify_sha256(pub, msg, sig);
                    wipe(msg);
                    pkey_free(pub);
                }
            }
            if (!commit_ok || !sig_ok) {
                wipe_request(r);
                reqs_.erase(it);
                later.push_back([this, request_id] {
                    emit_pairing(json{{"change", "dropped"}, {"request_id", request_id}, {"reason", "bad_reveal"}});
                });
                result = "unauthenticated";
            } else {
                Bytes key = pair_sas_key(exporter, e_.core_id, r.spki, nonce, r.core_nonce);
                r.sas_key = key;
                wipe(key);
                r.exporter = exporter;
                r.sas = pair_sas(r.sas_key);
                r.state = Request::Shown;
                int exp = expiry_sec(r.created_ms, now);
                json ev = {{"change", "requested"}, {"request_id", request_id}, {"name", r.name},
                           {"platform", r.platform}, {"sas", r.sas}, {"peer_class", r.peer_class},
                           {"expires_in_sec", int64_t(exp)}};
                later.push_back([this, ev] { emit_pairing(ev); });
                result = "";
            }
        }
    }
    run_later(later);
    return result;
}

bool ApprovalBook::has_pending() {
    std::lock_guard<std::mutex> g(mu_);
    return !reqs_.empty();
}

bool ApprovalBook::has(uint64_t conn) {
    std::lock_guard<std::mutex> g(mu_);
    for (auto& kv : reqs_) if (kv.second.conn == conn && !kv.second.conn_gone) return true;
    auto it = outcomes_.find(conn);
    if (it != outcomes_.end() && it->second.kind != ApprovalOutcome::Gone) return true;
    return false;
}

ApprovalOutcome ApprovalBook::take_outcome(uint64_t conn) {
    std::lock_guard<std::mutex> g(mu_);
    for (auto& kv : reqs_) {
        if (kv.second.conn == conn) return outcome_kind(ApprovalOutcome::Pending);
    }
    auto it = outcomes_.find(conn);
    if (it == outcomes_.end()) {
        auto gone = std::find(recent_gone_.begin(), recent_gone_.end(), conn);
        if (gone == recent_gone_.end()) return outcome_kind(ApprovalOutcome::None);
        recent_gone_.erase(gone);
        return outcome_kind(ApprovalOutcome::Gone);
    }
    ApprovalOutcome out = it->second;
    if (out.kind == ApprovalOutcome::Approved) delivered_approved_[conn] = out.device_id;
    wipe(it->second.token);
    wipe(it->second.server_proof);
    outcomes_.erase(it);
    return out;
}

void ApprovalBook::gone(uint64_t conn) {
    Activity activity(*this);
    std::vector<std::function<void()>> later;
    {
        std::lock_guard<std::mutex> g(mu_);
        bool marked_approving = false;
        auto rit = reqs_.end();
        for (auto it = reqs_.begin(); it != reqs_.end(); ++it) {
            if (it->second.conn == conn) {
                rit = it;
                break;
            }
        }
        if (rit != reqs_.end()) {
            Request& r = rit->second;
            if (r.state == Request::Approving) {
                r.conn_gone = true;
                marked_approving = true;
            } else {
                std::string id = rit->first;
                bool asked = (r.state == Request::Asked);
                wipe_request(r);
                reqs_.erase(rit);
                if (asked) {
                    later.push_back([this, id] {
                        emit_pairing(json{{"change", "dropped"}, {"request_id", id}, {"reason", "connection_closed"}});
                    });
                } else {
                    later.push_back([this, id] {
                        emit_pairing(json{{"change", "withdrawn"}, {"request_id", id}});
                    });
                }
            }
        }
        if (!marked_approving) {
            auto oit = outcomes_.find(conn);
            if (oit != outcomes_.end()) {
                if (oit->second.kind == ApprovalOutcome::Approved) {
                    std::string did = oit->second.device_id;
                    later.push_back([this, did] { emit_drop_device(did); });
                }
                wipe(oit->second.token);
                wipe(oit->second.server_proof);
                outcomes_.erase(oit);
            }
            auto dit = delivered_approved_.find(conn);
            if (dit != delivered_approved_.end()) delivered_approved_.erase(dit);
        }
    }
    run_later(later);
}

void ApprovalBook::undelivered(uint64_t conn) {
    Activity activity(*this);
    std::vector<std::function<void()>> later;
    {
        std::lock_guard<std::mutex> g(mu_);
        auto dit = delivered_approved_.find(conn);
        if (dit != delivered_approved_.end()) {
            std::string did = dit->second;
            delivered_approved_.erase(dit);
            later.push_back([this, did] { emit_drop_device(did); });
        }
        auto oit = outcomes_.find(conn);
        if (oit != outcomes_.end() && oit->second.kind == ApprovalOutcome::Approved) {
            std::string did = oit->second.device_id;
            wipe(oit->second.token);
            wipe(oit->second.server_proof);
            outcomes_.erase(oit);
            later.push_back([this, did] { emit_drop_device(did); });
        }
    }
    run_later(later);
}

void ApprovalBook::tick() {
    Activity activity(*this);
    std::vector<std::function<void()>> later;
    {
        std::lock_guard<std::mutex> g(mu_);
        int64_t now = now_ms();
        for (auto it = reqs_.begin(); it != reqs_.end();) {
            Request& r = it->second;
            if (r.state == Request::Asked && now - r.asked_ms > kRevealMs) {
                std::string id = it->first;
                wipe_request(r);
                it = reqs_.erase(it);
                later.push_back([this, id] {
                    emit_pairing(json{{"change", "dropped"}, {"request_id", id}, {"reason", "reveal_timeout"}});
                });
            } else if (r.state == Request::Shown && now >= r.created_ms + kExpiryMs) {
                std::string id = it->first;
                uint64_t conn = r.conn;
                wipe_request(r);
                it = reqs_.erase(it);
                put_outcome(conn, outcome_kind(ApprovalOutcome::Expired));
                later.push_back([this, id] {
                    emit_pairing(json{{"change", "expired"}, {"request_id", id}});
                });
            } else {
                ++it;
            }
        }
    }
    run_later(later);
}

std::vector<PendingRequest> ApprovalBook::list() {
    std::lock_guard<std::mutex> g(mu_);
    int64_t now = now_ms();
    std::vector<PendingRequest> out;
    for (auto& kv : reqs_) {
        Request& r = kv.second;
        if (r.state != Request::Shown || now >= r.created_ms + kExpiryMs) continue;
        PendingRequest p;
        p.request_id = kv.first;
        p.name = r.name;
        p.platform = r.platform;
        p.sas = r.sas;
        p.peer_class = r.peer_class;
        p.expires_in_sec = expiry_sec(r.created_ms, now);
        out.push_back(std::move(p));
    }
    return out;
}

std::string ApprovalBook::approve(const std::string& request_id, Role role, std::string& device_id_out) {
    Activity activity(*this);
    std::vector<std::function<void()>> later;
    Bytes spki, sas_key, exporter;
    std::string name, platform;
    bool go = false;
    std::string result = "not_found";
    {
        std::lock_guard<std::mutex> g(mu_);
        int64_t now = now_ms();
        auto it = reqs_.find(request_id);
        if (it == reqs_.end() || it->second.state != Request::Shown) {
            return "not_found";
        }
        Request& r = it->second;
        if (now >= r.created_ms + kExpiryMs) {
            uint64_t conn = r.conn;
            wipe_request(r);
            reqs_.erase(it);
            put_outcome(conn, outcome_kind(ApprovalOutcome::Expired));
            later.push_back([this, request_id] {
                emit_pairing(json{{"change", "expired"}, {"request_id", request_id}});
            });
        } else {
            r.state = Request::Approving;
            spki = r.spki;
            sas_key = r.sas_key;
            exporter = r.exporter;
            name = r.name;
            platform = r.platform;
            go = true;
        }
    }
    if (!go) {
        run_later(later);
        return "not_found";
    }
    BytesWiper ws(sas_key), we(exporter);
    if (role != Role::Admin && role != Role::Listener) role = Role::Listener;

    Bytes did_raw = random_bytes(16);
    std::string device_id = base32_crockford(did_raw.data(), did_raw.size(), true).substr(0, 26);
    Bytes token = random_bytes(32);
    std::string token_s = base64url(token.data(), token.size());
    wipe(token);
    StringWiper wt(token_s);
    std::string token_hash = to_hex(sha256(token_s));
    std::optional<std::string> nopt, popt;
    if (!name.empty()) nopt = name;
    if (!platform.empty()) popt = platform;
    Role assigned = role;
    bool ok = e_.auth && e_.auth->add_device(device_id, spki, token_hash, role, nopt, popt, &assigned, e_.owner_if_first);
    if (!ok) {
        {
            std::lock_guard<std::mutex> g(mu_);
            auto it = reqs_.find(request_id);
            if (it != reqs_.end() && it->second.state == Request::Approving) {
                if (it->second.conn_gone) {
                    uint64_t conn = it->second.conn;
                    wipe_request(it->second);
                    reqs_.erase(it);
                    put_outcome(conn, outcome_kind(ApprovalOutcome::Gone));
                } else {
                    it->second.state = Request::Shown;
                }
            }
        }
        run_later(later);
        return "busy";
    }
    {
        std::lock_guard<std::mutex> g(mu_);
        auto it = reqs_.find(request_id);
        if (it == reqs_.end() || it->second.state != Request::Approving || it->second.conn_gone) {
            if (it != reqs_.end()) {
                uint64_t conn = it->second.conn;
                wipe_request(it->second);
                reqs_.erase(it);
                put_outcome(conn, outcome_kind(ApprovalOutcome::Gone));
            }
            later.push_back([this, device_id] { emit_drop_device(device_id); });
        } else {
            uint64_t conn = it->second.conn;
            Bytes proof = pair_server_proof(sas_key, exporter, e_.core_id, device_id);
            ApprovalOutcome out;
            out.kind = ApprovalOutcome::Approved;
            out.device_id = device_id;
            out.token = token_s;
            out.role = assigned;
            out.server_proof = base64url(proof.data(), proof.size());
            wipe(proof);
            wipe_request(it->second);
            reqs_.erase(it);
            put_outcome(conn, std::move(out));
            later.push_back([this, request_id] {
                emit_pairing(json{{"change", "approved"}, {"request_id", request_id}});
            });
            later.push_back([this, device_id] { emit_device_paired(device_id); });
            device_id_out = device_id;
            result = "";
        }
    }
    run_later(later);
    return result;
}

std::string ApprovalBook::deny(const std::string& request_id) {
    Activity activity(*this);
    std::vector<std::function<void()>> later;
    std::string result;
    {
        std::lock_guard<std::mutex> g(mu_);
        int64_t now = now_ms();
        auto it = reqs_.find(request_id);
        if (it == reqs_.end() || it->second.state != Request::Shown) {
            result = "not_found";
        } else {
            Request& r = it->second;
            if (now >= r.created_ms + kExpiryMs) {
                uint64_t conn = r.conn;
                wipe_request(r);
                reqs_.erase(it);
                put_outcome(conn, outcome_kind(ApprovalOutcome::Expired));
                later.push_back([this, request_id] {
                    emit_pairing(json{{"change", "expired"}, {"request_id", request_id}});
                });
                result = "not_found";
            } else {
                uint64_t conn = r.conn;
                sources_[r.source].denied_until = now + kWindowMs;
                wipe_request(r);
                reqs_.erase(it);
                put_outcome(conn, outcome_kind(ApprovalOutcome::Denied));
                later.push_back([this, request_id] {
                    emit_pairing(json{{"change", "denied"}, {"request_id", request_id}});
                });
                result = "";
            }
        }
    }
    run_later(later);
    return result;
}

} // namespace fidenne
