// SPDX-License-Identifier: Apache-2.0
// The pairing UI words of fidenne_core_bridge (ABI 3) through the real OpenSSL transport against an in-process fake Core:
// a TLS 1.3 + WebSocket server on 127.0.0.1 that sends the hello and answers `pair` as a script says. No real Core is needed, so
// the contract v1.1 behaviour (admin.1 in the hello, retry_after_sec, a role in the pair answer) is exercised end to end even
// before a Core serves it:
//   fcr_hello_probe  - v1 and v1.1 hellos, the pin, hostile hellos, timeouts, nothing but a close frame is ever sent, no leaks;
//   fcr_pair_ex      - name / platform only to a Core that names admin.1, bad ones refused before connecting, the role,
//                      retry_after_sec 60 then 120 and the absent / non-lock cases, fcr_pair unchanged.
// Run under ASan/UBSan in CI. POSIX only (the Windows build skips it).
#include "fidenne_core_runtime.h"

#ifdef _WIN32
#include <cstdio>
int main() { std::printf("fcr fake core: skipped on Windows\n"); return 0; }
#else

#include "json.hpp"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using json = nlohmann::json;
using Clock = std::chrono::steady_clock;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

namespace {

std::string b64url(const uint8_t* p, size_t n) {
    std::string o(4 * ((n + 2) / 3) + 1, '\0');
    const int len = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(&o[0]), p, int(n));
    o.resize(size_t(len));
    for (char& c : o) { if (c == '+') c = '-'; else if (c == '/') c = '_'; }
    while (!o.empty() && o.back() == '=') o.pop_back();
    return o;
}
std::string hex(const uint8_t* p, size_t n) {
    static const char* d = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; ++i) { s += d[p[i] >> 4]; s += d[p[i] & 15]; }
    return s;
}

class FakeCore {
public:
    enum class Mode { Normal, SilentTcp, NoHello, CloseAtOnce };

    FakeCore() {
        EVP_PKEY_CTX* kc = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr);
        EVP_PKEY_keygen_init(kc);
        EVP_PKEY_CTX_set_group_name(kc, "P-256");
        EVP_PKEY_keygen(kc, &pkey_);
        EVP_PKEY_CTX_free(kc);
        cert_ = X509_new();
        X509_set_version(cert_, 2);
        ASN1_INTEGER_set(X509_get_serialNumber(cert_), 1);
        X509_gmtime_adj(X509_getm_notBefore(cert_), 0);
        X509_gmtime_adj(X509_getm_notAfter(cert_), 3600 * 24);
        X509_set_pubkey(cert_, pkey_);
        X509_sign(cert_, pkey_, EVP_sha256());
        unsigned char* der = nullptr;
        const int n = i2d_X509_PUBKEY(X509_get_X509_PUBKEY(cert_), &der);
        uint8_t h[32];
        unsigned hl = 0;
        EVP_Digest(der, size_t(n), h, &hl, EVP_sha256(), nullptr);
        OPENSSL_free(der);
        core_id = hex(h, 32);
        ctx_ = SSL_CTX_new(TLS_server_method());
        SSL_CTX_set_min_proto_version(ctx_, TLS1_3_VERSION);
        SSL_CTX_set_max_proto_version(ctx_, TLS1_3_VERSION);
        SSL_CTX_use_certificate(ctx_, cert_);
        SSL_CTX_use_PrivateKey(ctx_, pkey_);
        lfd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        int one = 1;
        setsockopt(lfd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = 0;
        bind(lfd_, reinterpret_cast<sockaddr*>(&a), sizeof a);
        listen(lfd_, 16);
        socklen_t sl = sizeof a;
        getsockname(lfd_, reinterpret_cast<sockaddr*>(&a), &sl);
        port = ntohs(a.sin_port);
        acceptor_ = std::thread([this] { accept_loop(); });
    }
    ~FakeCore() {
        stop_ = true;
        acceptor_.join();
        for (auto& t : conns_) t.join();
        ::close(lfd_);
        SSL_CTX_free(ctx_);
        X509_free(cert_);
        EVP_PKEY_free(pkey_);
    }

    // The script (set before a call; the server reads it per connection under the lock).
    void set(Mode m, bool pairing_open, const json& extra, const char* protocol = "fidenne-core.1") {
        settle();
        std::lock_guard<std::mutex> g(mu_);
        mode_ = m; pairing_open_ = pairing_open; extra_ = extra; protocol_ = protocol;
        pair_script_.clear(); pair_args_.clear(); texts_ = 0;
    }
    void script(const std::string& s) { std::lock_guard<std::mutex> g(mu_); pair_script_.push_back(s); }
    std::vector<json> pair_args() { std::lock_guard<std::mutex> g(mu_); return pair_args_; }
    int texts() { std::lock_guard<std::mutex> g(mu_); return texts_; }
    int connections() const { return connections_; }
    // Waits until every connection the server is serving has ended (the client closed it).
    void settle() { for (int i = 0; i < 300 && active_ > 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10)); }

    std::string core_id;
    int port = 0;

private:
    void accept_loop() {
        while (!stop_) {
            pollfd pf{lfd_, POLLIN, 0};
            if (poll(&pf, 1, 50) <= 0) continue;
            const int fd = accept(lfd_, nullptr, nullptr);
            if (fd < 0) continue;
            ++connections_;
            ++active_;
            conns_.emplace_back([this, fd] { serve(fd); --active_; });
        }
    }

    static bool read_some(SSL* ssl, std::string& buf) {
        char tmp[4096];
        const int r = SSL_read(ssl, tmp, sizeof tmp);
        if (r <= 0) return false;
        buf.append(tmp, size_t(r));
        return true;
    }
    static void send_text(SSL* ssl, const std::string& m) {
        std::string f;
        f.push_back(char(0x81));
        if (m.size() < 126) f.push_back(char(m.size()));
        else { f.push_back(126); f.push_back(char(m.size() >> 8)); f.push_back(char(m.size() & 0xFF)); }
        f += m;
        SSL_write(ssl, f.data(), int(f.size()));
    }

    void serve(int fd) {
        Mode mode; bool pairing_open; json extra; std::string protocol;
        { std::lock_guard<std::mutex> g(mu_); mode = mode_; pairing_open = pairing_open_; extra = extra_; protocol = protocol_; }
        if (mode == Mode::SilentTcp) {   // never starts TLS: the client's handshake must time out
            char b[64];
            while (recv(fd, b, sizeof b, 0) > 0) {}
            ::close(fd);
            return;
        }
        SSL* ssl = SSL_new(ctx_);
        SSL_set_fd(ssl, fd);
        if (SSL_accept(ssl) == 1) {
            std::string req;
            while (req.find("\r\n\r\n") == std::string::npos && req.size() < 8192 && read_some(ssl, req)) {}
            const size_t k = req.find("Sec-WebSocket-Key: ");
            if (k != std::string::npos) {
                const std::string key = req.substr(k + 19, req.find("\r\n", k) - (k + 19)) + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
                uint8_t sha[20];
                unsigned sl = 0;
                EVP_Digest(key.data(), key.size(), sha, &sl, EVP_sha1(), nullptr);
                std::string acc(64, '\0');
                acc.resize(size_t(EVP_EncodeBlock(reinterpret_cast<unsigned char*>(&acc[0]), sha, 20)));
                const std::string resp = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " + acc +
                                         "\r\nSec-WebSocket-Protocol: fidenne-core.1\r\n\r\n";
                SSL_write(ssl, resp.data(), int(resp.size()));
                uint8_t exporter[32];
                SSL_export_keying_material(ssl, exporter, 32, "EXPORTER-fidenne-core-1", 23, nullptr, 0, 0);
                if (mode == Mode::CloseAtOnce) {
                    const char c[2] = {char(0x88), 0};
                    SSL_write(ssl, c, 2);
                } else if (mode != Mode::NoHello) {
                    uint8_t nonce[32];
                    RAND_bytes(nonce, 32);
                    json hello = {{"type", "hello"}, {"protocol", protocol}, {"core_id", core_id}, {"nonce", b64url(nonce, 32)}, {"pairing_open", pairing_open}};
                    if (extra.is_object()) for (auto it = extra.begin(); it != extra.end(); ++it) hello[it.key()] = it.value();
                    send_text(ssl, hello.dump());
                }
                talk(ssl, exporter);
            }
        }
        SSL_free(ssl);
        ::close(fd);
    }

    // Client frames until it closes: counts text frames and answers `pair` from the script.
    void talk(SSL* ssl, const uint8_t exporter[32]) {
        std::string in;
        for (;;) {
            while (in.size() >= 2) {
                size_t len = uint8_t(in[1]) & 0x7F, h = 2;
                if (len == 126) { if (in.size() < 4) break; len = size_t(uint8_t(in[2])) << 8 | uint8_t(in[3]); h = 4; }
                if (in.size() < h + 4 + len) break;
                std::string p = in.substr(h + 4, len);
                for (size_t i = 0; i < p.size(); ++i) p[i] = char(p[i] ^ in[h + (i & 3)]);
                const uint8_t op = uint8_t(in[0]) & 0x0F;
                in.erase(0, h + 4 + len);
                if (op == 0x8) { const char c[2] = {char(0x88), 0}; SSL_write(ssl, c, 2); return; }
                if (op != 0x1) continue;
                const json j = json::parse(p, nullptr, false);
                std::string reply;
                {
                    std::lock_guard<std::mutex> g(mu_);
                    ++texts_;
                    if (j.is_object() && j.value("cmd", "") == "pair") {
                        pair_args_.push_back(j["args"]);
                        std::string s = pair_script_.empty() ? "ok" : pair_script_.front();
                        if (!pair_script_.empty()) pair_script_.pop_front();
                        reply = answer_pair(j["id"], s, exporter);
                    }
                }
                if (!reply.empty()) send_text(ssl, reply);
            }
            if (!read_some(ssl, in)) return;
        }
    }

    // "ok", "ok:<role>", "lock:<n>" (pairing_locked with data.retry_after_sec n), "lock" (no data), "refuse" (unauthenticated: a wrong code).
    std::string answer_pair(const json& id, const std::string& s, const uint8_t exporter[32]) {
        json r = {{"id", id}};
        if (s.rfind("lock", 0) == 0) {
            r["result"] = "refused";
            r["code"] = "pairing_locked";
            if (s.size() > 5) r["data"] = {{"retry_after_sec", std::atoi(s.c_str() + 5)}};
        } else if (s == "refuse") {
            r["result"] = "refused";
            r["code"] = "unauthenticated";
            r["data"] = {{"retry_after_sec", 60}};   // only a pairing_locked refusal carries a wait: this one must be ignored
        } else {
            const std::string device_id = "0dgtfzpvec85wvmz5jrd5b4xvr";
            const std::string msg = std::string("fidenne-pair-s1") + std::string(reinterpret_cast<const char*>(exporter), 32) + core_id + device_id;
            uint8_t mac[32];
            unsigned ml = 0;
            HMAC(EVP_sha256(), "0123456789AB", 12, reinterpret_cast<const unsigned char*>(msg.data()), msg.size(), mac, &ml);
            json d = {{"device_id", device_id}, {"token", "tok-abc"}, {"core_id", core_id}, {"server_proof", b64url(mac, 32)}};
            if (s.rfind("ok:", 0) == 0) d["role"] = s.substr(3);
            r["result"] = "ok";
            r["data"] = d;
        }
        return r.dump();
    }

    EVP_PKEY* pkey_ = nullptr;
    X509* cert_ = nullptr;
    SSL_CTX* ctx_ = nullptr;
    int lfd_ = -1;
    std::thread acceptor_;
    std::vector<std::thread> conns_;
    std::atomic<bool> stop_{false};
    std::atomic<int> active_{0}, connections_{0};
    std::mutex mu_;
    Mode mode_ = Mode::Normal;
    bool pairing_open_ = false;
    json extra_ = json::object();
    std::string protocol_ = "fidenne-core.1";
    std::deque<std::string> pair_script_;
    std::vector<json> pair_args_;
    int texts_ = 0;
};

json parse_free(char* js) {
    json j = js ? json::parse(js, nullptr, false) : json();
    fcr_free(js);
    return j.is_discarded() ? json("bad json") : j;
}

json probe(FakeCore& f, const char* pin, int timeout_ms, int* rc = nullptr, long long* ms = nullptr) {
    char* js = nullptr;
    const auto t0 = Clock::now();
    const int r = fcr_hello_probe("127.0.0.1", f.port, pin, timeout_ms, &js);
    if (ms) *ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count();
    if (rc) *rc = r;
    return parse_free(js);
}

json pair(FakeCore& f, const char* pem, const char* name, const char* platform, const char* pin = nullptr, bool ex = true, int* rc = nullptr) {
    char* js = nullptr;
    const int r = ex ? fcr_pair_ex("127.0.0.1", f.port, "0123-4567-89AB", pem, pin, name, platform, 4000, &js)
                     : fcr_pair("127.0.0.1", f.port, "0123-4567-89AB", pem, pin, 4000, &js);
    if (rc) *rc = r;
    return parse_free(js);
}

std::vector<std::string> list(const json& a) {
    std::vector<std::string> v;
    if (a.is_array()) for (const auto& x : a) if (x.is_string()) v.push_back(x.get<std::string>());
    return v;
}

void test_probe(FakeCore& f) {
    int rc = -1;
    // A v1 Core: hello with the five v1 keys only.
    f.set(FakeCore::Mode::Normal, false, json::object());
    json r = probe(f, nullptr, 3000, &rc);
    f.settle();
    CHECK(rc == 0 && r.value("ok", false) && r.value("core_id", "") == f.core_id && r.value("protocol", "") == "fidenne-core.1");
    CHECK(r.contains("pairing_open") && r["pairing_open"] == false && r.contains("claimed") && r["claimed"].is_null());
    CHECK(r.contains("features") && r["features"].is_array() && r["features"].empty());
    CHECK(f.texts() == 0);   // nothing but the WebSocket upgrade and a close frame: no pair, no auth, no request
    // An open window, a v1.1 Core that is not claimed yet.
    f.set(FakeCore::Mode::Normal, true, {{"features", {"admin.1", "claim.1", "pair.approve.1"}}, {"claimed", false}});
    r = probe(f, f.core_id.c_str(), 3000, &rc);
    f.settle();
    CHECK(rc == 0 && r["pairing_open"] == true && r["claimed"] == false && list(r["features"]) == std::vector<std::string>({"admin.1", "claim.1", "pair.approve.1"}));
    CHECK(f.texts() == 0);
    // Claimed, window shut.
    f.set(FakeCore::Mode::Normal, false, {{"features", {"admin.1"}}, {"claimed", true}});
    r = probe(f, f.core_id.c_str(), 3000, &rc);
    CHECK(rc == 0 && r["pairing_open"] == false && r["claimed"] == true && list(r["features"]) == std::vector<std::string>({"admin.1"}));
    // Wrong types are read as the safe value: window closed, claimed unknown, no features.
    f.set(FakeCore::Mode::Normal, false, {{"claimed", "yes"}, {"features", "admin.1"}});
    r = probe(f, nullptr, 3000, &rc);
    CHECK(rc == 0 && r["pairing_open"] == false && r["claimed"].is_null() && r["features"].empty());
    // The pin: a Core with another key is refused before the upgrade request is sent.
    f.set(FakeCore::Mode::Normal, true, json::object());
    const std::string other(64, 'a');
    r = probe(f, other.c_str(), 3000, &rc);
    f.settle();
    CHECK(rc == 1 && r.value("ok", true) == false && r.value("code", "") == "core_id_mismatch" && f.texts() == 0);
    // A hello the library does not accept (another protocol id): bad_hello, reported as a failure.
    f.set(FakeCore::Mode::Normal, true, json::object(), "fidenne-core.2");
    r = probe(f, nullptr, 3000, &rc);
    CHECK(rc == 1 && r.value("code", "") == "bad_hello");
    // The Core closes the connection at once, or says nothing: a bounded wait, a clear code.
    f.set(FakeCore::Mode::CloseAtOnce, false, json::object());
    r = probe(f, nullptr, 3000, &rc);
    CHECK(rc == 1 && r.value("code", "") == "closed");
    long long ms = 0;
    f.set(FakeCore::Mode::NoHello, false, json::object());
    r = probe(f, nullptr, 400, &rc, &ms);
    CHECK(rc == 1 && r.value("code", "") == "timeout" && ms >= 300 && ms < 2000);
    f.set(FakeCore::Mode::SilentTcp, false, json::object());
    r = probe(f, nullptr, 400, &rc, &ms);
    CHECK(rc == 1 && r.value("ok", true) == false && (r.value("code", "") == "tls_handshake" || r.value("code", "") == "timeout") && ms < 3000);
    // Arguments.
    char* js = nullptr;
    CHECK(fcr_hello_probe(nullptr, 1, nullptr, 100, &js) == 1 && parse_free(js).value("code", "") == "bad_args");
    CHECK(fcr_hello_probe("127.0.0.1", 0, nullptr, 100, &js) == 1 && parse_free(js).value("code", "") == "bad_args");
    CHECK(fcr_hello_probe("127.0.0.1", 70000, nullptr, 100, &js) == 1 && parse_free(js).value("code", "") == "bad_args");
    CHECK(fcr_hello_probe("127.0.0.1", f.port, "not-a-core-id", 100, &js) == 1 && parse_free(js).value("code", "") == "bad_args");
    CHECK(fcr_hello_probe("127.0.0.1", 1, nullptr, 1000, &js) == 1 && parse_free(js).value("code", "") == "connect");   // nothing listens on port 1
    f.set(FakeCore::Mode::Normal, false, json::object());
    CHECK(fcr_hello_probe("127.0.0.1", f.port, nullptr, 2000, nullptr) == 0);   // out_json may be NULL
    // No leaks, no descriptor left behind: many probes in a row (ASan reports a leak at exit).
    f.set(FakeCore::Mode::Normal, true, {{"features", {"admin.1"}}, {"claimed", true}});
    int good = 0;
    for (int i = 0; i < 60; ++i) {
        r = probe(f, f.core_id.c_str(), 3000, &rc);
        if (rc == 0 && r.value("ok", false)) ++good;
    }
    CHECK(good == 60);
    f.settle();
    CHECK(f.texts() == 0);
}

void test_pair(FakeCore& f, const char* pem) {
    int rc = -1;
    // A v1 Core (no features): the call succeeds and name / platform are not on the wire (a v1 Core refuses unknown arguments).
    f.set(FakeCore::Mode::Normal, true, json::object());
    json r = pair(f, pem, "Desk PC", "windows", nullptr, true, &rc);
    f.settle();
    CHECK(rc == 0 && r.value("paired", false) && r.value("core_id", "") == f.core_id && r.value("device_id", "") == "0dgtfzpvec85wvmz5jrd5b4xvr" &&
          r.value("token", "") == "tok-abc" && r.value("role", "x").empty() && r["meta_sent"] == false);
    auto args = f.pair_args();
    CHECK(args.size() == 1 && args[0].size() == 2 && args[0].contains("device_pub") && args[0].contains("proof"));
    // A Core that names admin.1: both are sent; the role comes back.
    f.set(FakeCore::Mode::Normal, true, {{"features", {"admin.1", "claim.1"}}, {"claimed", false}});
    f.script("ok:owner");
    r = pair(f, pem, "Desk PC", "windows", f.core_id.c_str(), true, &rc);
    f.settle();
    args = f.pair_args();
    CHECK(rc == 0 && r.value("paired", false) && r.value("role", "") == "owner" && r["meta_sent"] == true && r.value("token", "") == "tok-abc");
    CHECK(args.size() == 1 && args[0].size() == 4 && args[0].value("name", "") == "Desk PC" && args[0].value("platform", "") == "windows");
    // Only one of the two, or neither (NULL and "" leave an argument out).
    f.set(FakeCore::Mode::Normal, true, {{"features", {"admin.1"}}});
    r = pair(f, pem, "Only name", nullptr);
    CHECK(r.value("paired", false) && r["meta_sent"] == true);
    r = pair(f, pem, "", "linux");
    CHECK(r.value("paired", false) && r["meta_sent"] == true);
    r = pair(f, pem, nullptr, "");
    CHECK(r.value("paired", false) && r["meta_sent"] == false);
    f.settle();
    args = f.pair_args();
    CHECK(args.size() == 3 && args[0].size() == 3 && args[0].value("name", "") == "Only name" && args[1].size() == 3 && args[1].value("platform", "") == "linux" &&
          args[2].size() == 2);
    // Another feature set without admin.1: not sent.
    f.set(FakeCore::Mode::Normal, true, {{"features", {"events.1", "pair.approve.1"}}, {"claimed", true}});
    r = pair(f, pem, "Desk PC", "windows");
    f.settle();
    CHECK(r.value("paired", false) && r["meta_sent"] == false && f.pair_args().size() == 1 && f.pair_args()[0].size() == 2);
    // fcr_pair (ABI 1/2) is unchanged: no metadata, the same result keys plus role.
    f.set(FakeCore::Mode::Normal, true, {{"features", {"admin.1"}}});
    r = pair(f, pem, nullptr, nullptr, nullptr, false, &rc);
    f.settle();
    CHECK(rc == 0 && r.value("paired", false) && r["meta_sent"] == false && f.pair_args().size() == 1 && f.pair_args()[0].size() == 2);
    // The lock doubles 60 then 120 and the app reads the wait from the failure JSON; an absent wait is 0.
    f.set(FakeCore::Mode::Normal, true, {{"features", {"admin.1"}}});
    f.script("lock:60"); f.script("lock:120"); f.script("lock"); f.script("lock:900"); f.script("lock:901"); f.script("lock:0"); f.script("refuse");
    const int want[] = {60, 120, 0, 900, 0, 0, 0};
    for (int i = 0; i < 7; ++i) {
        r = pair(f, pem, "Desk PC", "windows", nullptr, true, &rc);
        CHECK(rc == 1 && r.value("paired", true) == false && r.value("code", "") == (i == 6 ? "unauthenticated" : "pairing_locked") &&
              r.contains("retry_after_sec") && r["retry_after_sec"].is_number_integer() && r.value("retry_after_sec", -1) == want[i]);
    }
    // The old call reads it too.
    f.script("lock:60");
    r = pair(f, pem, nullptr, nullptr, nullptr, false, &rc);
    CHECK(rc == 1 && r.value("code", "") == "pairing_locked" && r.value("retry_after_sec", -1) == 60);
    // Failures that are not a refusal carry retry_after_sec 0 as well.
    const std::string other(64, 'b');
    r = pair(f, pem, "Desk PC", "windows", other.c_str(), true, &rc);
    CHECK(rc == 1 && r.value("code", "") == "core_id_mismatch" && r.value("retry_after_sec", -1) == 0);
    char* js = nullptr;
    CHECK(fcr_pair_ex("127.0.0.1", 1, "0123-4567-89AB", pem, nullptr, "Desk PC", "windows", 1000, &js) == 1);
    r = parse_free(js);
    CHECK(r.value("code", "") == "connect" && r.value("retry_after_sec", -1) == 0);
    // A bad name or platform is refused before any connection is made.
    f.settle();
    const int before = f.connections();
    const std::string long_name(65, 'a');
    const char* bad_names[] = {"bad\x01name", "tab\there", "\xff\xfe", long_name.c_str(), "zero\xe2\x80\x8b" "width", "Mac\xe2\x80\xae" "cod.exe"};
    for (const char* n : bad_names) {
        r = pair(f, pem, n, "windows", nullptr, true, &rc);
        CHECK(rc == 1 && r.value("code", "") == "bad_args" && r.value("retry_after_sec", -1) == 0);
    }
    for (const char* p : {"beos", "Windows", "windows ", "tvos"}) {
        r = pair(f, pem, "Desk PC", p, nullptr, true, &rc);
        CHECK(rc == 1 && r.value("code", "") == "bad_args");
    }
    CHECK(f.connections() == before);
    // The code and the key are still checked first, as for fcr_pair.
    CHECK(fcr_pair_ex("127.0.0.1", f.port, "short", pem, nullptr, "n", "windows", 500, &js) == 1 && parse_free(js).value("code", "") == "bad_code_format");
    CHECK(fcr_pair_ex("127.0.0.1", f.port, "0123-4567-89AB", "no key", nullptr, "n", "windows", 500, &js) == 1 && parse_free(js).value("code", "") == "bad_key");
    CHECK(fcr_pair_ex(nullptr, f.port, "0123-4567-89AB", pem, nullptr, "n", "windows", 500, &js) == 1 && parse_free(js).value("code", "") == "bad_args");
    CHECK(f.connections() == before);
    // Names at the limits are sent as given: 64 code points of 3 bytes each.
    std::string wide;
    for (int i = 0; i < 64; ++i) wide += "\xea\xb0\x80";   // U+AC00
    f.set(FakeCore::Mode::Normal, true, {{"features", {"admin.1"}}});
    r = pair(f, pem, wide.c_str(), "android");
    f.settle();
    CHECK(r.value("paired", false) && f.pair_args().size() == 1 && f.pair_args()[0].value("name", "") == wide);
}

} // namespace

int main() {
    CHECK(fcr_init() == 0);
    char* pem = nullptr;
    CHECK(fcr_key_generate(&pem) == 0 && pem);
    {
        FakeCore fake;
        test_probe(fake);
        test_pair(fake, pem);
    }
    fcr_free(pem);
    std::printf("fcr fake core: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}

#endif
