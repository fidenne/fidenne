// SPDX-License-Identifier: Apache-2.0
// C-05 slice 1 tests: ClaimWindow, ApprovalBook, AuthDb::add_owner, driven by
// tests/contract/pairing_vectors.json with a fake clock. Usage:
//   fidenne-pairing-tests <tests/contract dir>
#include "common/util.hpp"
#include "core/admin_rpc.hpp"
#include "core/approval.hpp"
#include "core/authdb.hpp"
#include "core/claim.hpp"
#include "json.hpp"
#include "net/tls.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace fidenne;
using json = nlohmann::json;

static int g_fail = 0, g_pass = 0;
static void check(bool c, const std::string& what) {
    if (c) { ++g_pass; return; }
    ++g_fail;
    std::printf("FAIL %s\n", what.c_str());
}
#define CHECK(c) check((c), std::string(__FILE__ ":") + std::to_string(__LINE__) + " " #c)

namespace {

const std::string CORE_ID = "bc7fa23659e4f328c08dc2b7587fe092d545af5e06619964717411a32a305c42";
const std::string OWNER_SEED = "owner0000000000000000000000";

// ---- safe JSON helpers (vendored JSON_NOEXCEPTION: never read a wrong type) ----
std::string str(const json& j, const char* k) {
    return j.is_object() && j.contains(k) && j[k].is_string() ? j[k].get<std::string>() : std::string();
}
bool has_str(const json& j, const char* k) { return j.is_object() && j.contains(k) && j[k].is_string(); }
int64_t i64(const json& j, const char* k, int64_t def = 0) {
    return j.is_object() && j.contains(k) && j[k].is_number_integer() ? j[k].get<int64_t>() : def;
}
const json& arr(const json& j, const char* k) {
    static const json empty = json::array();
    return j.is_object() && j.contains(k) && j[k].is_array() ? j[k] : empty;
}
std::optional<Bytes> hexb(const json& j, const char* k) {
    if (!j.is_object() || !j.contains(k) || !j[k].is_string()) return std::nullopt;
    return from_hex(j[k].get<std::string>());
}
std::optional<Bytes> b64b(const json& j, const char* k) {
    if (!j.is_object() || !j.contains(k) || !j[k].is_string()) return std::nullopt;
    return base64url_decode(j[k].get<std::string>());
}
bool load(const std::string& p, json& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    std::stringstream ss;
    ss << f.rdbuf();
    out = json::parse(ss.str(), nullptr, false);
    return !out.is_discarded();
}

std::string make_dir() {
    std::error_code ec;
    std::string base = std::filesystem::canonical("/tmp", ec).string();
    if (ec) base = "/tmp";
    std::string t = base + "/fid-pairing-XXXXXX";
    std::vector<char> b(t.begin(), t.end());
    b.push_back(0);
    char* d = ::mkdtemp(b.data());
    return d ? d : "";
}
void rm_rf(const std::string& d) {
    if (d.size() < 8) return;
    std::error_code ec;
    std::filesystem::remove_all(d, ec);
}

struct Rec {
    mutable std::mutex mu;
    std::vector<json> pairing;
    std::vector<std::string> paired, dropped;
    std::atomic<int64_t> clock{0};
};

ApprovalBook::Env base_env(Rec& rec, AuthDb* auth) {
    ApprovalBook::Env env;
    env.auth = auth;
    env.core_id = CORE_ID;
    env.now = [&rec] { return rec.clock.load(); };
    env.pairing_event = [&rec](const json& j) { std::lock_guard<std::mutex> g(rec.mu); rec.pairing.push_back(j); };
    env.device_paired = [&rec](const std::string& id) { std::lock_guard<std::mutex> g(rec.mu); rec.paired.push_back(id); };
    env.drop_device = [&rec](const std::string& id) { std::lock_guard<std::mutex> g(rec.mu); rec.dropped.push_back(id); };
    return env;
}

bool has_event(const Rec& rec, const std::string& change, const std::string& id, const std::string& reason = "") {
    std::lock_guard<std::mutex> g(rec.mu);
    for (const auto& j : rec.pairing) {
        if (str(j, "change") != change) continue;
        if (!id.empty() && str(j, "request_id") != id) continue;
        if (!reason.empty() && str(j, "reason") != reason) continue;
        return true;
    }
    return false;
}
int event_count(const Rec& rec, const std::string& change) {
    std::lock_guard<std::mutex> g(rec.mu);
    int n = 0;
    for (const auto& j : rec.pairing) if (str(j, "change") == change) ++n;
    return n;
}
size_t paired_count(const Rec& rec) {
    std::lock_guard<std::mutex> g(rec.mu);
    return rec.paired.size();
}
std::vector<std::string> dropped_copy(const Rec& rec) {
    std::lock_guard<std::mutex> g(rec.mu);
    return rec.dropped;
}

struct DeviceKey {
    EVP_PKEY* key = nullptr;
    Bytes spki;
    DeviceKey() {
        key = p256_generate();
        if (key) spki = pkey_spki_der(key);
    }
    ~DeviceKey() { if (key) pkey_free(key); }
    DeviceKey(const DeviceKey&) = delete;
    DeviceKey& operator=(const DeviceKey&) = delete;
};

// Request + reveal with a valid commit/signature; returns the reveal code ("" = shown).
std::string request_shown(ApprovalBook& book, const DeviceKey& dk, const Bytes& nonce, const Bytes& exporter,
                          uint64_t conn, const std::string& source, const std::string& peer_class,
                          const std::string& name, const std::string& platform, std::string& id_out,
                          Bytes& sig_out, json* data_out = nullptr) {
    Bytes commit = pair_commit(nonce);
    json data;
    std::string code = book.request(conn, source, peer_class, dk.spki, commit, name, platform, data);
    if (!code.empty()) return code;
    id_out = str(data, "request_id");
    if (data_out) *data_out = data;
    Bytes msg = pair_reveal_msg(exporter, CORE_ID, nonce);
    sig_out = ecdsa_sign_sha256(dk.key, msg);
    return book.reveal(conn, id_out, nonce, sig_out, exporter);
}

// ---------------------------------------------------------------- 1. source_keys
void test_source_keys(const json& root) {
    const json& lock = root.contains("claim_lockout") ? root["claim_lockout"] : json::object();
    const json& keys = arr(lock, "source_keys");
    bool ok = !keys.empty();
    for (const auto& e : keys) {
        if (!e.is_object() || !has_str(e, "addr") || !has_str(e, "key")) { ok = false; continue; }
        if (source_key(str(e, "addr")) != str(e, "key")) ok = false;
    }
    CHECK(ok);
    CHECK(source_key("").empty());
    CHECK(source_key("not-an-ip").empty());
    CHECK(source_key("192.0.2.7") == "v4:c0000207");
}

// ---------------------------------------------------------------- 2. lockout
void test_lockout(const json& root) {
    const json& lock = root.contains("claim_lockout") ? root["claim_lockout"] : json::object();
    const json& bo = arr(lock, "backoff_sec");
    std::vector<int> backoff;
    for (const auto& v : bo) if (v.is_number_integer()) backoff.push_back(int(v.get<int64_t>()));
    CHECK(backoff.size() >= 7);
    if (backoff.size() < 7) backoff = {60, 120, 240, 480, 900, 900, 900};
    CHECK(int(i64(lock, "fails_per_lock", 0)) == 3);
    CHECK(i64(lock, "global_fail_cap", 0) == ClaimWindow::kFailCap);

    ClaimWindow w;
    int64_t now = 1000000;
    w.open(now, "7KQ2MX4P9TRB", false);
    bool ok = w.is_open(now) && w.code() == "7KQ2MX4P9TRB" && !w.from_file();
    std::string src = source_key("192.0.2.7");
    std::string other = source_key("203.0.113.9");
    ok = ok && !src.empty() && !other.empty();
    for (int round = 0; round < 7; ++round) {
        int want = backoff[round];
        if (round == 0 && w.locked_for_sec(src, now) != 0) ok = false;
        if (w.miss(src, now) != 0) ok = false;
        if (w.miss(src, now) != 0) ok = false;
        if (w.miss(src, now) != want) ok = false;
        if (w.locked_for_sec(src, now) != want) ok = false;
        if (w.locked_for_sec(other, now) != 0) ok = false;
        if (!w.is_open(now)) ok = false;
    }
    ok = ok && w.miss(other, now) == 0 && w.locked_for_sec(other, now) == 0;
    CHECK(ok);

    // A lock expires on time and a fresh source starts at 60 s again.
    ClaimWindow w2;
    int64_t n2 = 2000000;
    w2.open(n2, "CODE12345678", false);
    bool ok2 = w2.miss("s", n2) == 0 && w2.miss("s", n2) == 0 && w2.miss("s", n2) == 60 &&
               w2.locked_for_sec("s", n2) == 60 &&
               w2.locked_for_sec("s", n2 + 59000) == 1 &&
               w2.locked_for_sec("s", n2 + 60000) == 0;
    CHECK(ok2);

    // The 10,000th failure closes the window.
    ClaimWindow w3;
    int64_t n3 = 3000000;
    w3.open(n3, "ABCDEFGHJKMN", false);
    bool cap_ok = true;
    for (int i = 0; i < ClaimWindow::kFailCap; ++i) {
        if (w3.miss("s" + std::to_string(i), n3) != 0) cap_ok = false;
        if (w3.is_open(n3) != (i < ClaimWindow::kFailCap - 1)) cap_ok = false;
    }
    CHECK(cap_ok);
    CHECK(!w3.is_open(n3));
}

// ---------------------------------------------------------------- 3. expiry
void test_expiry() {
    ClaimWindow w;
    int64_t t = 7000000;
    w.open(t, "CODE12345678", true);
    CHECK(w.is_open(t));
    CHECK(w.from_file());
    CHECK(w.code() == "CODE12345678");
    CHECK(w.expires_in_sec(t) == 1800);
    CHECK(w.is_open(t + 1799100));
    CHECK(w.expires_in_sec(t + 1799100) == 1);
    CHECK(!w.is_open(t + 1800000));
    CHECK(w.expires_in_sec(t + 1800000) == 0);
    w.close();
    CHECK(!w.is_open(t));
    CHECK(!w.from_file());
    CHECK(w.code().empty());
    CHECK(w.expires_in_sec(t) == 0);
}

// ---------------------------------------------------------------- 4. sas_vectors
void test_sas_vectors(const json& root) {
    const json& vec = arr(root, "sas");
    CHECK(!vec.empty());
    for (const auto& e : vec) {
        std::string name = str(e, "name");
        auto exp = hexb(e, "exporter_hex");
        auto pub = hexb(e, "device_pub_der_hex");
        auto dn = hexb(e, "device_nonce_hex");
        auto cn = hexb(e, "core_nonce_hex");
        auto commit = b64b(e, "commit_b64url");
        auto sk = hexb(e, "sas_key_hex");
        auto sp = b64b(e, "server_proof_b64url");
        auto sm = hexb(e, "request_sig_msg_hex");
        std::string core_id = str(e, "core_id");
        std::string device_id = str(e, "device_id");
        std::string sas = str(e, "sas");
        bool have = exp && pub && dn && cn && commit && sk && sp && sm && !core_id.empty() && !device_id.empty() && !sas.empty();
        check(have, "sas vector " + name + " well-formed");
        if (!have) continue;
        bool ok = pair_commit(*dn) == *commit;
        ok = ok && pair_sas_key(*exp, core_id, *pub, *dn, *cn) == *sk;
        ok = ok && pair_sas(*sk) == sas;
        ok = ok && pair_server_proof(*sk, *exp, core_id, device_id) == *sp;
        ok = ok && pair_reveal_msg(*exp, core_id, *dn) == *sm;
        ok = ok && sas.size() == 6 && sas.substr(0, 3) + " " + sas.substr(3) == str(e, "sas_display");
        check(ok, "sas vector " + name);
    }
}

// ---------------------------------------------------------------- 5. limits
void test_limits(const json& root) {
    const json& lim = root.contains("approval_limits") ? root["approval_limits"] : json::object();
    const int open_max = int(i64(lim, "open_requests_max", 3));
    const int per10 = int(i64(lim, "per_source_per_10min", 6));
    const int64_t cooldown_ms = i64(lim, "deny_cooldown_sec", 600) * 1000;
    const int64_t expiry_sec = i64(lim, "expiry_sec", 120);
    CHECK(open_max == 3 && per10 == 6 && cooldown_ms == 600000 && expiry_sec == 120);

    DeviceKey dk;
    CHECK(dk.key != nullptr && dk.spki.size() == 91);
    Bytes commit(32, 0x11);

    {   // 3 open, 4th busy; unrevealed ones count and are not listed
        Rec rec;
        rec.clock.store(1000000);
        ApprovalBook book(base_env(rec, nullptr));
        json data;
        CHECK(book.request(1, "src1", "lan", dk.spki, commit, "Phone", "android", data).empty());
        CHECK(str(data, "request_id").size() == 26);
        CHECK(i64(data, "expires_in_sec", 0) == 120);
        std::string cn_s = str(data, "core_nonce");
        auto cn = base64url_decode(cn_s);
        CHECK(cn && cn->size() == 32);
        CHECK(book.request(2, "src2", "lan", dk.spki, commit, "Phone", "android", data).empty());
        CHECK(book.request(3, "src3", "lan", dk.spki, commit, "Phone", "android", data).empty());
        CHECK(book.request(4, "src4", "lan", dk.spki, commit, "Phone", "android", data) == "busy");
        CHECK(book.list().empty());
        CHECK(book.has(1));
        rec.clock.fetch_add(10100);
        book.tick();
        CHECK(event_count(rec, "dropped") == 3);
        CHECK(book.list().empty());
        json d2;
        CHECK(book.request(5, "src5", "lan", dk.spki, commit, "Phone", "android", d2).empty());
        CHECK(!book.has(1));
    }

    {   // one per source and one per connection
        Rec rec;
        rec.clock.store(2000000);
        ApprovalBook book(base_env(rec, nullptr));
        json data;
        CHECK(book.request(11, "srcA", "lan", dk.spki, commit, "Phone", "android", data).empty());
        CHECK(book.request(12, "srcA", "lan", dk.spki, commit, "Phone", "android", data) == "busy");
        CHECK(book.request(11, "srcB", "lan", dk.spki, commit, "Phone", "android", data) == "busy");
        CHECK(book.list().empty());
    }

    {   // 6 per 10 minutes, unrevealed requests count; after 600 s allowed again
        Rec rec;
        rec.clock.store(3000000);
        ApprovalBook book(base_env(rec, nullptr));
        json data;
        bool ok = true;
        for (int i = 0; i < per10; ++i) {
            uint64_t conn = uint64_t(100 + i);
            if (!book.request(conn, "srcX", "lan", dk.spki, commit, "Phone", "android", data).empty()) ok = false;
            book.gone(conn);
        }
        CHECK(ok);
        CHECK(book.request(200, "srcX", "lan", dk.spki, commit, "Phone", "android", data) == "rate_limited");
        rec.clock.fetch_add(600000);
        CHECK(book.request(201, "srcX", "lan", dk.spki, commit, "Phone", "android", data).empty());
    }

    {   // denial: rate_limited, other sources unaffected, allowed again after 600 s
        Rec rec;
        rec.clock.store(4000000);
        ApprovalBook book(base_env(rec, nullptr));
        Bytes nonce(32, 0x42);
        Bytes exporter(32, 0x55);
        std::string id;
        Bytes sig;
        CHECK(request_shown(book, dk, nonce, exporter, 301, "srcD", "lan", "Galaxy S26", "android", id, sig).empty());
        auto ls = book.list();
        CHECK(ls.size() == 1);
        if (ls.size() == 1) {
            CHECK(ls[0].request_id == id && ls[0].name == "Galaxy S26" && ls[0].platform == "android");
            CHECK(ls[0].peer_class == "lan" && ls[0].sas.size() == 6 && ls[0].expires_in_sec == 120);
            for (char c : ls[0].sas) CHECK(c >= '0' && c <= '9');
        }
        CHECK(book.deny(id).empty());
        CHECK(book.list().empty());
        ApprovalOutcome o = book.take_outcome(301);
        CHECK(o.kind == ApprovalOutcome::Denied);
        CHECK(has_event(rec, "denied", id));
        json data;
        CHECK(book.request(302, "srcD", "lan", dk.spki, commit, "Phone", "android", data) == "rate_limited");
        CHECK(book.request(303, "srcE", "lan", dk.spki, commit, "Phone", "android", data).empty());
        book.gone(303);
        rec.clock.fetch_add(cooldown_ms);
        CHECK(book.request(304, "srcD", "lan", dk.spki, commit, "Phone", "android", data).empty());
    }
}

// ---------------------------------------------------------------- 6. reveal
void test_reveal() {
    DeviceKey dk;
    CHECK(dk.key != nullptr && dk.spki.size() == 91);
    Bytes nonce(32, 0x31);
    Bytes exporter(32, 0x77);
    Bytes exporter2(32, 0x88);
    Bytes commit = pair_commit(nonce);

    {   // 10.1 s late: tick drops it, a later reveal is not_found
        Rec rec;
        rec.clock.store(5000000);
        ApprovalBook book(base_env(rec, nullptr));
        json data;
        CHECK(book.request(1, "late", "lan", dk.spki, commit, "Phone", "android", data).empty());
        std::string id = str(data, "request_id");
        rec.clock.fetch_add(10100);
        book.tick();
        CHECK(has_event(rec, "dropped", id, "reveal_timeout"));
        Bytes msg = pair_reveal_msg(exporter, CORE_ID, nonce);
        Bytes sig = ecdsa_sign_sha256(dk.key, msg);
        CHECK(book.reveal(1, id, nonce, sig, exporter) == "not_found");
        CHECK(book.list().empty());
        CHECK(book.take_outcome(1).kind == ApprovalOutcome::None);
    }

    {   // direct reveal 10.1 s late also drops it
        Rec rec;
        rec.clock.store(5100000);
        ApprovalBook book(base_env(rec, nullptr));
        json data;
        CHECK(book.request(1, "late2", "lan", dk.spki, commit, "Phone", "android", data).empty());
        std::string id = str(data, "request_id");
        rec.clock.fetch_add(10100);
        Bytes msg = pair_reveal_msg(exporter, CORE_ID, nonce);
        Bytes sig = ecdsa_sign_sha256(dk.key, msg);
        CHECK(book.reveal(1, id, nonce, sig, exporter) == "not_found");
        CHECK(has_event(rec, "dropped", id, "reveal_timeout"));
    }

    {   // twice: second reveal is busy, request is shown once
        Rec rec;
        rec.clock.store(5200000);
        ApprovalBook book(base_env(rec, nullptr));
        std::string id;
        Bytes sig;
        CHECK(request_shown(book, dk, nonce, exporter, 2, "twice", "lan", "Phone", "android", id, sig).empty());
        CHECK(has_event(rec, "requested", id));
        const json* ev = nullptr;
        {
            std::lock_guard<std::mutex> g(rec.mu);
            for (auto& j : rec.pairing) if (str(j, "change") == "requested") ev = &j;
        }
        CHECK(ev != nullptr);
        if (ev) {
            CHECK(str(*ev, "request_id") == id && str(*ev, "name") == "Phone" && str(*ev, "platform") == "android");
            CHECK(str(*ev, "peer_class") == "lan" && str(*ev, "sas").size() == 6);
            CHECK(i64(*ev, "expires_in_sec", 0) >= 1 && i64(*ev, "expires_in_sec", 0) <= 120);
        }
        CHECK(book.reveal(2, id, nonce, sig, exporter) == "busy");
        CHECK(rec.pairing.size() == 1);
        CHECK(book.take_outcome(2).kind == ApprovalOutcome::Pending);
        CHECK(book.list().size() == 1);
    }

    {   // foreign connection: not_found, request stays open for its own connection
        Rec rec;
        rec.clock.store(5300000);
        ApprovalBook book(base_env(rec, nullptr));
        json data;
        CHECK(book.request(3, "foreign", "lan", dk.spki, commit, "Phone", "android", data).empty());
        std::string id = str(data, "request_id");
        Bytes msg = pair_reveal_msg(exporter, CORE_ID, nonce);
        Bytes sig = ecdsa_sign_sha256(dk.key, msg);
        CHECK(book.reveal(4, id, nonce, sig, exporter) == "not_found");
        CHECK(rec.pairing.empty());
        CHECK(book.list().empty());
        CHECK(book.reveal(3, id, nonce, sig, exporter).empty());
        CHECK(book.list().size() == 1);
    }

    {   // a nonce with one wrong bit: unauthenticated + dropped bad_reveal
        Rec rec;
        rec.clock.store(5400000);
        ApprovalBook book(base_env(rec, nullptr));
        json data;
        CHECK(book.request(5, "bitflip", "lan", dk.spki, commit, "Phone", "android", data).empty());
        std::string id = str(data, "request_id");
        Bytes bad = nonce;
        bad[5] ^= 0x01;
        Bytes msg = pair_reveal_msg(exporter, CORE_ID, bad);
        Bytes sig = ecdsa_sign_sha256(dk.key, msg);
        CHECK(book.reveal(5, id, bad, sig, exporter) == "unauthenticated");
        CHECK(has_event(rec, "dropped", id, "bad_reveal"));
        CHECK(book.list().empty());
        Bytes msg0 = pair_reveal_msg(exporter, CORE_ID, nonce);
        Bytes sig0 = ecdsa_sign_sha256(dk.key, msg0);
        CHECK(book.reveal(5, id, nonce, sig0, exporter) == "not_found");
        CHECK(book.take_outcome(5).kind == ApprovalOutcome::None);
    }

    {   // a signature over another exporter (replay on another connection)
        Rec rec;
        rec.clock.store(5500000);
        ApprovalBook book(base_env(rec, nullptr));
        json data;
        CHECK(book.request(6, "replay", "lan", dk.spki, commit, "Phone", "android", data).empty());
        std::string id = str(data, "request_id");
        Bytes msg = pair_reveal_msg(exporter2, CORE_ID, nonce);
        Bytes sig = ecdsa_sign_sha256(dk.key, msg);
        CHECK(book.reveal(6, id, nonce, sig, exporter) == "unauthenticated");
        CHECK(has_event(rec, "dropped", id, "bad_reveal"));
        CHECK(book.list().empty());
    }
}

// ---------------------------------------------------------------- 7. approve_race
void test_approve_race() {
    std::string dir = make_dir();
    {
        AuthDb db;
        CHECK(db.open(dir + "/auth.db"));
        Bytes owner_pub = random_bytes(91);
        CHECK(db.add_owner(OWNER_SEED, owner_pub, "h", std::nullopt, std::nullopt, nullptr));

        Rec rec;
        ApprovalBook::Env env = base_env(rec, &db);
        env.drop_device = [&](const std::string& id) {
            db.revoke(id);
            std::lock_guard<std::mutex> g(rec.mu);
            rec.dropped.push_back(id);
        };
        ApprovalBook book(env);

        DeviceKey dk;
        CHECK(dk.key != nullptr && dk.spki.size() == 91);
        Bytes nonce(32, 0x5a);
        Bytes exporter(32, 0x7b);
        Bytes commit = pair_commit(nonce);

        {   // gone() between the database write in add_device and the end of approve()
            rec.clock.store(1000000);
            std::string id;
            Bytes sig;
            CHECK(request_shown(book, dk, nonce, exporter, 10, "src_gone", "lan", "Phone", "android", id, sig).empty());
            const size_t before = db.devices().size();
            AuthDb::write_fault_hook() = [&](const char* op) {
                if (std::strcmp(op, "add_device") == 0) book.gone(10);
                return false;
            };
            std::string did_out;
            std::string code = book.approve(id, Role::Listener, did_out);
            AuthDb::write_fault_hook() = nullptr;
            CHECK(code == "not_found");
            CHECK(paired_count(rec) == 0);
            auto devs = db.devices();
            CHECK(devs.size() == before + 1);
            std::string new_id;
            for (auto& d : devs) if (d.device_id != OWNER_SEED) new_id = d.device_id;
            CHECK(!new_id.empty());
            if (!new_id.empty()) {
                auto row = db.device(new_id);
                CHECK(row && row->revoked_at != 0);
                auto dropped = dropped_copy(rec);
                CHECK(dropped.size() == 1);
                if (dropped.size() == 1) CHECK(dropped[0] == new_id);
            }
            CHECK(book.take_outcome(10).kind == ApprovalOutcome::Gone);
        }

        {   // two threads approve the same id 1,000 times: exactly one "" each time
            bool ok = true;
            for (int i = 0; i < 1000; ++i) {
                rec.clock.store(2000000 + int64_t(i) * 700000);
                uint64_t conn = uint64_t(1000 + i);
                std::string id;
                Bytes sig;
                if (!request_shown(book, dk, nonce, exporter, conn, "race_src", "lan", "Phone", "android", id, sig).empty()) {
                    ok = false;
                    break;
                }
                std::string o1, o2, c1, c2;
                std::thread t1([&] { c1 = book.approve(id, Role::Listener, o1); });
                std::thread t2([&] { c2 = book.approve(id, Role::Admin, o2); });
                t1.join();
                t2.join();
                bool one = c1.empty() != c2.empty();
                bool none_bad = (c1.empty() || c1 == "not_found") && (c2.empty() || c2 == "not_found");
                if (!one || !none_bad) ok = false;
                ApprovalOutcome o = book.take_outcome(conn);
                if (o.kind != ApprovalOutcome::Approved) ok = false;
                if (c1.empty() && o.role != Role::Listener) ok = false;
                if (c2.empty() && o.role != Role::Admin) ok = false;
                book.gone(conn);
            }
            CHECK(ok);
            CHECK(paired_count(rec) == 1000);
        }

        {   // approve against deny
            bool ok = true;
            size_t paired_before = paired_count(rec);
            int approve_wins = 0;
            for (int i = 0; i < 100; ++i) {
                rec.clock.store(2000000 + int64_t(1000 + i) * 700000);
                uint64_t conn = uint64_t(5000 + i);
                std::string id;
                Bytes sig;
                if (!request_shown(book, dk, nonce, exporter, conn, "race_src", "lan", "Phone", "android", id, sig).empty()) {
                    ok = false;
                    break;
                }
                std::string out, c_appr, c_deny;
                std::thread ta([&] { c_appr = book.approve(id, Role::Listener, out); });
                std::thread td([&] { c_deny = book.deny(id); });
                ta.join();
                td.join();
                bool one = c_appr.empty() != c_deny.empty();
                bool none_bad = (c_appr.empty() || c_appr == "not_found") && (c_deny.empty() || c_deny == "not_found");
                if (!one || !none_bad) ok = false;
                ApprovalOutcome o = book.take_outcome(conn);
                if (c_appr.empty()) {
                    ++approve_wins;
                    if (o.kind != ApprovalOutcome::Approved) ok = false;
                } else {
                    if (o.kind != ApprovalOutcome::Denied) ok = false;
                }
                book.gone(conn);
            }
            CHECK(ok);
            CHECK(paired_count(rec) - paired_before == size_t(approve_wins));
        }

        {   // approve against tick at 120 s
            bool ok = true;
            for (int i = 0; i < 100; ++i) {
                int64_t t0 = 2000000 + int64_t(1100 + i) * 700000;
                rec.clock.store(t0);
                uint64_t conn = uint64_t(7000 + i);
                std::string id;
                Bytes sig;
                if (!request_shown(book, dk, nonce, exporter, conn, "race_src", "lan", "Phone", "android", id, sig).empty()) {
                    ok = false;
                    break;
                }
                rec.clock.store(t0 + 120000);
                std::string out, c_appr;
                std::thread tt([&] { book.tick(); });
                std::thread ta([&] { c_appr = book.approve(id, Role::Listener, out); });
                tt.join();
                ta.join();
                ApprovalOutcome o = book.take_outcome(conn);
                if (c_appr.empty()) {
                    if (o.kind != ApprovalOutcome::Approved) ok = false;
                } else {
                    if (c_appr != "not_found" || o.kind != ApprovalOutcome::Expired) ok = false;
                }
                book.gone(conn);
            }
            CHECK(ok);
        }
    }
    rm_rf(dir);
}

// ---------------------------------------------------------------- 8. two_owners
void test_two_owners() {
    std::string dir = make_dir();
    {
        AuthDb db;
        CHECK(db.open(dir + "/auth.db"));
        Bytes pub = random_bytes(32);
        std::string prev;
        CHECK(db.add_owner("owner1", pub, "h", std::nullopt, std::nullopt, &prev));
        CHECK(prev.empty());
        CHECK(db.add_owner("owner2", pub, "h", std::string("Pixel"), std::string("android"), &prev));
        CHECK(prev == "owner1");
        auto d1 = db.device("owner1"), d2 = db.device("owner2");
        CHECK(d1 && d1->role == Role::Admin);
        CHECK(d2 && d2->role == Role::Owner && d2->name && *d2->name == "Pixel");
        CHECK(d2 && d2->platform && *d2->platform == "android");

        auto count_owners = [&]() {
            int n = 0;
            for (auto& d : db.devices()) if (d.revoked_at == 0 && d.role == Role::Owner) ++n;
            return n;
        };
        CHECK(count_owners() == 1);

        // Fault at every write point: the owner before is still the owner, nothing inserted.
        std::vector<std::string> ops = {"add_owner", "add_owner_demote", "add_device", "add_owner_commit"};
        for (auto& op : ops) {
            AuthDb::write_fault_hook() = [&op](const char* x) { return op == x; };
            bool ok = db.add_owner("fault-" + op, pub, "h", std::nullopt, std::nullopt, &prev);
            AuthDb::write_fault_hook() = nullptr;
            CHECK(!ok);
            CHECK(count_owners() == 1);
            auto row = db.device("owner2");
            CHECK(row && row->role == Role::Owner);
            CHECK(!db.device("fault-" + op).has_value());
        }
        for (int fail_at = 1; fail_at <= 4; ++fail_at) {
            int calls = 0;
            AuthDb::write_fault_hook() = [&](const char*) { ++calls; return calls == fail_at; };
            bool ok = db.add_owner("fault-n" + std::to_string(fail_at), pub, "h", std::nullopt, std::nullopt, &prev);
            AuthDb::write_fault_hook() = nullptr;
            CHECK(!ok);
            CHECK(db.device("owner2") && db.device("owner2")->role == Role::Owner);
            CHECK(count_owners() == 1);
            CHECK(!db.device("fault-n" + std::to_string(fail_at)).has_value());
        }

        // 8 threads call add_owner with different ids 200 times: always exactly one owner.
        std::atomic<int> failed{0};
        std::atomic<bool> stop{false};
        std::atomic<int> bad_snap{0};
        std::thread mon([&] {
            while (!stop.load()) {
                int owners = 0;
                for (auto& d : db.devices()) if (d.revoked_at == 0 && d.role == Role::Owner) ++owners;
                if (owners != 1) bad_snap.fetch_add(1);
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
        std::vector<std::thread> th;
        for (int t = 0; t < 8; ++t) {
            th.emplace_back([&, t] {
                for (int i = 0; i < 200; ++i) {
                    std::string id = "t" + std::to_string(t) + "_" + std::to_string(i);
                    if (!db.add_owner(id, pub, "h", std::nullopt, std::nullopt, nullptr)) failed.fetch_add(1);
                }
            });
        }
        for (auto& x : th) x.join();
        stop.store(true);
        mon.join();
        CHECK(failed.load() == 0);
        CHECK(bad_snap.load() == 0);
        CHECK(count_owners() == 1);
        CHECK(db.devices().size() == 2 + 8 * 200);
    }
    rm_rf(dir);
}

// ---------------------------------------------------------------- 9. memory
void test_memory() {
    DeviceKey dk;
    Bytes commit(32, 0x11);
    Rec rec;
    rec.clock.store(9000000);
    ApprovalBook book(base_env(rec, nullptr));
    bool ok = true;
    for (int i = 0; i < 2000; ++i) {
        uint64_t conn = uint64_t(i + 1);
        json data;
        std::string code = book.request(conn, "v4:" + std::to_string(i), "lan", dk.spki, commit, "Phone", "android", data);
        if (i < 1024) {
            if (!code.empty()) ok = false;
            book.gone(conn);
        } else {
            if (code != "busy") ok = false;
        }
    }
    CHECK(ok);
    // A source already remembered still works; after 600 s a new source is admitted again.
    json data;
    CHECK(book.request(5000, "v4:0", "lan", dk.spki, commit, "Phone", "android", data).empty());
    CHECK(book.has_pending());
    book.gone(5000);
    CHECK(!book.has_pending());
    CHECK(book.take_outcome(1).kind == ApprovalOutcome::None);
    CHECK(book.take_outcome(5000).kind == ApprovalOutcome::None);
    rec.clock.fetch_add(600001);
    CHECK(book.request(5001, "v4:new", "lan", dk.spki, commit, "Phone", "android", data).empty());
    CHECK(book.has_pending());
}

// ---------------------------------------------------------------- 10. app host: no device becomes owner
void test_app_host_no_owner() {
    std::string dir = make_dir();
    {
        AuthDb db;
        CHECK(db.open(dir + "/auth.db", dir + "/backups"));
        Bytes pub{1, 2, 3};
        Role r = Role::None;
        CHECK(db.add_device("appdev1", pub, "h", Role::Listener, std::nullopt, std::nullopt, &r, false));
        CHECK(r == Role::Listener && db.device("appdev1")->role == Role::Listener);
        CHECK(!db.has_active_owner());
        CHECK(db.add_device("appdev2", pub, "h", Role::Admin, std::nullopt, std::nullopt, &r, false));
        CHECK(r == Role::Admin && db.device("appdev2")->role == Role::Admin);
        CHECK(db.add_device("appdev3", pub, "h", Role::Owner, std::nullopt, std::nullopt, &r, false));
        CHECK(r == Role::Listener && db.device("appdev3")->role == Role::Listener);
        CHECK(!db.has_active_owner());

        Rec rec;
        rec.clock.store(1000000);
        ApprovalBook::Env env = base_env(rec, &db);
        env.owner_if_first = false;
        ApprovalBook book(env);
        DeviceKey dk;
        CHECK(dk.key != nullptr && dk.spki.size() == 91);
        Bytes nonce(32, 0x21);
        Bytes exporter(32, 0x44);
        std::string id;
        Bytes sig;
        CHECK(request_shown(book, dk, nonce, exporter, 201, "v4:0a000021", "lan", "App listener", "android", id, sig).empty());
        std::string did;
        CHECK(book.approve(id, Role::Listener, did).empty());
        auto row = db.device(did);
        CHECK(row && row->role == Role::Listener);
        CHECK(!db.has_active_owner());

        std::string id2;
        Bytes sig2;
        CHECK(request_shown(book, dk, nonce, exporter, 202, "v4:0a000022", "lan", "App admin", "android", id2, sig2).empty());
        std::string did2;
        CHECK(book.approve(id2, Role::Admin, did2).empty());
        auto row2 = db.device(did2);
        CHECK(row2 && row2->role == Role::Admin);
        CHECK(!db.has_active_owner());
    }
    rm_rf(dir);
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s <tests/contract dir>\n", argv[0]);
        return 2;
    }
    json root;
    bool loaded = load(std::string(argv[1]) + "/pairing_vectors.json", root);
    check(loaded, "pairing_vectors.json parses");
    if (!loaded) {
        std::printf("pairing tests: %d passed, %d failed\n", g_pass, g_fail);
        return 1;
    }
    check(root.is_object() && str(root, "contract") == "fidenne-core.1", "pairing_vectors.json header");
    test_source_keys(root);
    test_lockout(root);
    test_expiry();
    test_sas_vectors(root);
    test_limits(root);
    test_reveal();
    test_approve_race();
    test_two_owners();
    test_memory();
    test_app_host_no_owner();
    std::printf("pairing tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
