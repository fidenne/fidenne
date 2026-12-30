// SPDX-License-Identifier: GPL-3.0-only
// Pairing window, claim window and the first-device proof exchange (pair command).
#include "server_internal.hpp"
#include "admin_rpc.hpp"
#include "common/log.hpp"
#include "common/qr_text.hpp"
#include "common/util.hpp"

#include "platform/signal.hpp"
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include "platform/files.hpp"
#include <utility>

namespace fidenne {

using detail::cat;
using detail::str_bytes;

namespace {

int add_lock_sec(int64_t locked_until_ms, int64_t now) {
    if (locked_until_ms <= now) return 0;
    int64_t rem = locked_until_ms - now;
    int64_t sec = (rem + 999) / 1000;
    if (sec < 1) sec = 1;
    if (sec > 900) sec = 900;
    return int(sec);
}

} // namespace

// ---------------- claim ----------------
std::string Server::open_claim(bool from_file) {
    if (core_.cfg.host_type == "app") return "unsupported";   // the app is the owner: no claim window
    if (!core_.cfg.serve_enabled) return "serve_disabled";
    std::lock_guard<std::mutex> turn(pair_turn_mu_);
    if (!local_admin_open()) return "serve_disabled";
    const bool recovery = core_.claimed();
    claimed_cache_.store(recovery);
    Bytes rb = random_bytes(8);
    std::string code = base32_crockford(rb.data(), rb.size(), false).substr(0, 12);
    int64_t now = mono_ms();
    {
        std::lock_guard<std::mutex> g(pair_mu_);
        claim_.open(now, code, from_file);
        claim_was_recovery_ = recovery;
        claim_print_ms_ = now;
        claim_opened_ms_ = now;
    }
    log::info("claim_window_opened", {{"file", int64_t(from_file)}, {"recovery", int64_t(recovery)}});
    publish_event("pairing", {{"change", "window_opened"}});
    platform::wake_wait();   // main loop prints the code and ticks the window
    return "";
}

int Server::claim_expires_in_sec() {
    std::lock_guard<std::mutex> g(pair_mu_);
    return claim_.expires_in_sec(mono_ms());
}

// ---------------- pairing ----------------
std::string Server::open_pairing_window(int ttl_sec, Role role, std::string& code_out) {
    std::lock_guard<std::mutex> turn(pair_turn_mu_);
    if (!local_admin_open()) return "serve_disabled";
    {
        std::lock_guard<std::mutex> g(pair_mu_);
        if (add_locked_until_ms_ > mono_ms()) return "pairing_locked";
    }
    if (!core_.cfg.serve_enabled) return "serve_disabled";
    if (role != Role::Admin && role != Role::Listener) role = Role::Listener;
    ttl_sec = std::max(30, std::min(300, ttl_sec));
    Bytes rb = random_bytes(8);
    std::string code = base32_crockford(rb.data(), rb.size(), false).substr(0, 12);
    {
        std::lock_guard<std::mutex> g(pair_mu_);
        pair_code_ = code;   // one add window at a time: reopening replaces the code
        pair_old_code_ = std::exchange(pair_last_code_, code);
        pair_expires_ms_ = mono_ms() + int64_t(ttl_sec) * 1000;
        pair_role_ = role;
        add_fails_ = 0;
        add_locked_until_ms_ = 0;
    }
    publish_event("pairing", {{"change", "window_opened"}});
    code_out = code;
    log::info("pairing_opened", {{"ttl_sec", int64_t(ttl_sec)}, {"role", std::string(role_name(role))}});
    platform::wake_wait();   // main loop ticks the expiry
    return "";
}

bool Server::take_window() {
    bool had = !pair_code_.empty();
    pair_code_.clear();
    return had;
}

bool Server::close_pairing() {
    std::lock_guard<std::mutex> turn(pair_turn_mu_);
    bool was = false, took = false;
    {
        std::lock_guard<std::mutex> g(pair_mu_);
        was = !pair_code_.empty() && mono_ms() < pair_expires_ms_;
        took = take_window();
        pair_expires_ms_ = 0;
        if (was) log::info("pairing_closed");
    }
    if (took) publish_event("pairing", {{"change", "window_closed"}});
    return was;
}

void Server::tick() {
    approvals_->tick();
    std::unique_lock<std::mutex> turn(pair_turn_mu_, std::try_to_lock);
    if (!turn) return;
    bool add_closed = false, claim_closed_time = false, do_print = false;
    std::string print_code;
    bool print_recovery = false;
    int64_t print_now = 0, print_opened = 0;
    {
        std::lock_guard<std::mutex> g(pair_mu_);
        int64_t now = mono_ms();
        if (!pair_code_.empty() && now >= pair_expires_ms_) add_closed = take_window();
        if (!claim_.code().empty() && !claim_.is_open(now)) {
            claim_.close();
            claim_closed_time = true;
        } else if (claim_.is_open(now) && now >= claim_print_ms_) {
            do_print = true;
            print_code = claim_.code();
            print_recovery = claim_was_recovery_;
            print_now = now;
            print_opened = claim_opened_ms_;
        }
    }
    if (add_closed) publish_event("pairing", {{"change", "window_closed"}});
    if (claim_closed_time) {
        log::info("claim_window_closed", {{"reason", "time"}});
        publish_event("pairing", {{"change", "window_closed"}});
    }
    if (do_print) {
        std::vector<std::string> addrs;
        {
            std::lock_guard<std::mutex> bg(bind_mu_);
            for (auto& [ip, fd] : listeners_) {
                auto c = listener_class_.find(ip);
                if (c != listener_class_.end() && c->second == "lan") addrs.push_back(ip);
            }
        }
        if (!addrs.empty() || print_now - print_opened >= 10000) {
            std::string addr_list;
            for (auto& ip : addrs) {
                if (!addr_list.empty()) addr_list += ",";
                addr_list += (ip.find(':') != std::string::npos ? "[" + ip + "]" : ip) + ":" + std::to_string(core_.cfg.port);
            }
            std::string pretty = print_code.substr(0, 4) + "-" + print_code.substr(4, 4) + "-" + print_code.substr(8, 4);
            std::string uri = "fidenne-core://pair?v=1&id=" + core_.core_id + "&c=" + print_code + "&a=" + addr_list;
            if (print_recovery)
                std::printf("Fidenne Core: the claim window is open. The device that claims becomes the owner, "
                            "the owner until now becomes an admin. Claim code: %s  (valid for 30 minutes)\n",
                            pretty.c_str());
            else
                std::printf("Fidenne Core: this Core has no owner yet. Claim code: %s  (valid for 30 minutes)\n",
                            pretty.c_str());
            std::printf("Open Fidenne, choose \"Add Core\", and type the code or scan:\n");
            std::string qr = qr_text(uri);
            std::fwrite(qr.data(), 1, qr.size(), stdout);
            std::fflush(stdout);
            {
                std::lock_guard<std::mutex> g(pair_mu_);
                if (claim_.is_open(print_now)) claim_print_ms_ = print_now + 300000;
            }
        }
    }
}

json Server::open_pairing(std::string& code_out, std::string& err, Role role) {
    std::string code;
    err = open_pairing_window(120, role, code);   // default caller (CLI window): shell access = admin (§7.2)
    if (err == "pairing_locked") {
        int64_t sec = 0;
        {
            std::lock_guard<std::mutex> g(pair_mu_);
            sec = add_lock_sec(add_locked_until_ms_, mono_ms());
        }
        return {{"locked_for_sec", std::max<int64_t>(1, sec)}};
    }
    if (!err.empty()) return json::object();
    code_out = code;
    json addrs = json::array();
    {
        std::lock_guard<std::mutex> g(bind_mu_);
        for (auto& [ip, fd] : listeners_) if (listener_class_[ip] == "lan") addrs.push_back(ip);
    }
    return {{"code", code.substr(0, 4) + "-" + code.substr(4, 4) + "-" + code.substr(8, 4)}, {"expires_in_sec", 120},
            {"core_id", core_.core_id}, {"port", core_.cfg.port}, {"lan_addresses", addrs}};
}

json Server::pairing_status() {
    std::lock_guard<std::mutex> g(pair_mu_);
    int64_t now = mono_ms();
    int64_t left = pair_code_.empty() ? 0 : std::max<int64_t>(0, (pair_expires_ms_ - now) / 1000);
    int64_t locked = add_lock_sec(add_locked_until_ms_, now);
    return {{"open", left > 0}, {"expires_in_sec", left}, {"fail_count", add_fails_}, {"locked_for_sec", locked}};
}

bool Server::try_pair(TlsConn& c, const json& args, const Bytes& exporter, json& data, std::string& code) {
    if (std::string cls = peer_class(c); cls != "lan") { code = "not_lan"; log::warn("pair_refused_not_lan", {{"peer_class", cls}}); return false; }

    // Shape first (v1.1 optional name/platform, PROTOCOL.md §7.2), before any window or lock lookup.
    std::optional<std::string> name, platform;
    if (args.contains("name")) {
        if (!args["name"].is_string()) { code = "bad_request"; return false; }
        std::string n = args["name"].get<std::string>();
        if (!AdminRpc::valid_name(n)) { code = "bad_request"; return false; }
        name = n;
    }
    if (args.contains("platform")) {
        static const char* kPlatforms[] = {"windows", "macos", "linux", "ios", "ipados", "android"};
        bool known = false;
        if (args["platform"].is_string()) {
            std::string p = args["platform"].get<std::string>();
            for (const char* x : kPlatforms) if (p == x) { known = true; break; }
        }
        if (!known) { code = "bad_request"; return false; }
        platform = args["platform"].get<std::string>();
    }
    std::string pub_s = args.contains("device_pub") && args["device_pub"].is_string() ? args["device_pub"].get<std::string>() : std::string();
    std::string proof_s = args.contains("proof") && args["proof"].is_string() ? args["proof"].get<std::string>() : std::string();
    auto pub = base64url_decode(pub_s);
    auto proof = base64url_decode(proof_s);
    if (!pub || !proof || pub->size() > 200 || proof->size() != 32) { code = "bad_request"; return false; }
    EVP_PKEY* k = pkey_from_spki_der(*pub);
    if (!k) { code = "bad_request"; return false; }
    pkey_free(k);

    // Until the end of this attempt nobody else pairs, opens or closes a window: what is read here stays true.
    std::lock_guard<std::mutex> turn(pair_turn_mu_);
    const int64_t now = mono_ms();
    const std::string src_key = source_key(c.peer_ip());
    std::string add_code, old_code, claim_code;
    bool add_open = false, add_expired = false, add_just_expired = false;
    bool claim_open = false, claim_closed_time = false;
    bool claim_from_file = false, claim_recovery = false;
    Role window_role = Role::Admin;
    int claim_lock_sec = 0, add_lock_sec_now = 0;
    {
        std::lock_guard<std::mutex> g(pair_mu_);
        if (!pair_code_.empty() && now >= pair_expires_ms_) add_just_expired = take_window();
        if (add_just_expired) add_expired = true;
        if (!pair_code_.empty() && now < pair_expires_ms_) {
            add_open = true;
            add_code = pair_code_;
            old_code = pair_old_code_;
            window_role = pair_role_;
        }
        if (!claim_.is_open(now)) {
            if (!claim_.code().empty()) {
                claim_.close();
                claim_closed_time = true;
            }
        } else {
            claim_open = true;
            claim_code = claim_.code();
            claim_from_file = claim_.from_file();
            claim_recovery = claim_was_recovery_;
            claim_lock_sec = claim_.locked_for_sec(src_key, now);
        }
        add_lock_sec_now = add_lock_sec(add_locked_until_ms_, now);
    }
    if (add_expired || claim_closed_time) {
        if (add_expired) publish_event("pairing", {{"change", "window_closed"}});
        if (claim_closed_time) {
            log::info("claim_window_closed", {{"reason", "time"}});
            publish_event("pairing", {{"change", "window_closed"}});
        }
    }

    if (!claim_open && !add_open) {
        if (add_lock_sec_now > 0) {
            code = "pairing_locked";
            data = {{"retry_after_sec", add_lock_sec_now}};
        } else {
            code = "pairing_closed";
        }
        return false;
    }
    if (claim_open && !add_open && claim_lock_sec > 0) {
        code = "pairing_locked";
        data = {{"retry_after_sec", claim_lock_sec}};
        return false;
    }

    const bool claim_try = claim_open && claim_lock_sec == 0;
    const bool add_try = add_open;
    std::string label = "fidenne-pair-c1";
    Bytes msg = cat({{label.data(), label.size()}, {exporter.data(), exporter.size()}, {pub->data(), pub->size()}});
    bool claim_match = false, add_match = false;
    if (claim_try) {
        Bytes expect = hmac_sha256(str_bytes(claim_code), msg.data(), msg.size());
        claim_match = const_time_eq(expect.data(), proof->data(), 32);
    }
    if (add_try) {
        Bytes expect = hmac_sha256(str_bytes(add_code), msg.data(), msg.size());
        add_match = const_time_eq(expect.data(), proof->data(), 32);
    }

    if (claim_match || add_match) {
        Bytes did_raw = random_bytes(16);
        std::string device_id = base32_crockford(did_raw.data(), did_raw.size(), true).substr(0, 26);
        Bytes token = random_bytes(32);
        std::string token_s = base64url(token.data(), token.size());
        std::string token_hash = to_hex(sha256(token_s));
        Role role = Role::Listener;
        auto remove_claim_file = [this] {
            std::string path = core_.cfg.config_dir + "/claim";
            if (fileops::unlink(path.c_str()) != 0 && fileops::access(path.c_str(), F_OK) == 0)
                log::warn("claim_file_left", {{"errno", int64_t(errno)}});
        };
        if (claim_match) {
            std::string prev_owner;
            if (!core_.auth.add_owner(device_id, *pub, token_hash, name, platform, &prev_owner)) { code = "busy"; return false; }
            claimed_cache_.store(true);
            {
                std::lock_guard<std::mutex> g(pair_mu_);
                claim_.close();
                add_fails_ = 0;
                add_locked_until_ms_ = 0;
            }
            role = Role::Owner;
            log::info("claim_window_closed", {{"reason", "done"}});
            log::info("claimed", {{"device", device_id.substr(0, 8)}, {"recovery", int64_t(claim_recovery)}});
            if (claim_from_file) remove_claim_file();
            publish_event("devices", {{"change", "paired"}, {"device_id", device_id}});
            if (!prev_owner.empty()) publish_event("devices", {{"change", "role_changed"}, {"device_id", prev_owner}});
            publish_event("pairing", {{"change", "window_closed"}});
        } else {
            if (!core_.auth.add_device(device_id, *pub, token_hash, window_role, name, platform, &role,
                                       core_.cfg.host_type != "app")) { code = "busy"; return false; }
            if (role == Role::Owner) claimed_cache_.store(true);
            bool add_window_closed = false;
            {
                std::lock_guard<std::mutex> g(pair_mu_);
                add_window_closed = take_window();
                add_fails_ = 0;
                add_locked_until_ms_ = 0;
                if (role == Role::Owner) claim_.close();
            }
            if (role == Role::Owner && claim_open) {
                log::info("claim_window_closed", {{"reason", "done"}});
                if (claim_from_file) remove_claim_file();
            }
            publish_event("devices", {{"change", "paired"}, {"device_id", device_id}});
            if (add_window_closed) publish_event("pairing", {{"change", "window_closed"}});
        }
        std::string sl = "fidenne-pair-s1";
        Bytes smsg = cat({{sl.data(), sl.size()}, {exporter.data(), exporter.size()}, {core_.core_id.data(), core_.core_id.size()}, {device_id.data(), device_id.size()}});
        Bytes sproof = hmac_sha256(str_bytes(claim_match ? claim_code : add_code), smsg.data(), smsg.size());
        data = {{"device_id", device_id}, {"token", token_s}, {"core_id", core_.core_id},
                {"server_proof", base64url(sproof.data(), sproof.size())}, {"role", role_name(role)}};
        log::info("device_paired", {{"device", device_id.substr(0, 8)}, {"role", std::string(role_name(role))}});
        return true;
    }

    // The code of the add window before this one is late, not a guess: its window is closed, and it does not count here.
    if (!old_code.empty()) {
        Bytes late = hmac_sha256(str_bytes(old_code), msg.data(), msg.size());
        if (const_time_eq(late.data(), proof->data(), 32)) {
            code = "pairing_closed";
            log::info("pairing_late_code");
            return false;
        }
    }

    bool claim_locked_log = false, claim_closed_limit = false, add_locked_log = false, add_closed_by_limit = false;
    int claim_lock_log_sec = 0, add_fails_log = 0, retry_sec = 0;
    bool source_may_try = false;
    {
        std::lock_guard<std::mutex> g(pair_mu_);
        if (claim_try) {
            int lock_s = claim_.miss(src_key, now);
            if (lock_s > 0) {
                claim_locked_log = true;
                claim_lock_log_sec = lock_s;
            }
            if (!claim_.is_open(now)) claim_closed_limit = true;
        }
        if (add_open) {
            ++add_fails_;
            if (add_fails_ >= 3) {
                add_locked_until_ms_ = now + 60000;
                add_closed_by_limit = take_window();
                add_locked_log = true;
                add_fails_log = add_fails_;
            }
        }
        bool claim_can_try = claim_open && claim_.is_open(now) && claim_.locked_for_sec(src_key, now) == 0;
        bool add_can_try = add_open && !add_closed_by_limit && add_locked_until_ms_ <= now;
        source_may_try = claim_can_try || add_can_try;
        if (claim_.is_open(now)) retry_sec = claim_.locked_for_sec(src_key, now);
        if (retry_sec <= 0) retry_sec = add_lock_sec(add_locked_until_ms_, now);
    }
    if (claim_locked_log) log::warn("claim_source_locked", {{"sec", int64_t(claim_lock_log_sec)}});
    if (claim_closed_limit) {
        log::info("claim_window_closed", {{"reason", "limit"}});
        publish_event("pairing", {{"change", "window_closed"}});
    }
    if (add_locked_log) log::warn("pairing_locked", {{"fails", int64_t(add_fails_log)}});
    if (add_closed_by_limit) publish_event("pairing", {{"change", "window_closed"}});
    if (source_may_try) {
        code = "unauthenticated";
        log::warn("pairing_bad_proof", {{"fails", int64_t(add_fails_log)}});
    } else {
        code = "pairing_locked";
        if (retry_sec > 0) data = {{"retry_after_sec", retry_sec}};
    }
    return false;
}

} // namespace fidenne
