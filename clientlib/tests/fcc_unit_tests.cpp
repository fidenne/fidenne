// SPDX-License-Identifier: Apache-2.0
// Unit tests for the shared client library. The library itself never uses
// OpenSSL; the tests use it as the independent reference for SHA-256, HMAC,
// SPKI and ECDSA, and play the server side of the protocol by hand.
#include "fidenne_core_client.h"
#include "json.hpp"
#include "dr_wav.h"

#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/sha.h>
#include <openssl/x509.h>
#include <FLAC/stream_encoder.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

using json = nlohmann::json;
using Bytes = std::vector<uint8_t>;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

namespace {

std::string hex(const uint8_t* p, size_t n) { static const char* d = "0123456789abcdef"; std::string s; for (size_t i = 0; i < n; ++i) { s += d[p[i] >> 4]; s += d[p[i] & 15]; } return s; }
std::string b64url(const uint8_t* p, size_t n) {
    static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string o; size_t i = 0;
    for (; i + 2 < n; i += 3) { uint32_t v = p[i] << 16 | p[i + 1] << 8 | p[i + 2]; o += t[v >> 18]; o += t[(v >> 12) & 63]; o += t[(v >> 6) & 63]; o += t[v & 63]; }
    if (n - i == 1) { uint32_t v = p[i] << 16; o += t[v >> 18]; o += t[(v >> 12) & 63]; }
    else if (n - i == 2) { uint32_t v = p[i] << 16 | p[i + 1] << 8; o += t[v >> 18]; o += t[(v >> 12) & 63]; o += t[(v >> 6) & 63]; }
    return o;
}
Bytes b64url_dec(const std::string& s) {
    Bytes o; uint32_t v = 0; int bits = 0;
    for (char c : s) {
        int x = (c >= 'A' && c <= 'Z') ? c - 'A' : (c >= 'a' && c <= 'z') ? c - 'a' + 26 : (c >= '0' && c <= '9') ? c - '0' + 52 : c == '-' ? 62 : c == '_' ? 63 : -1;
        if (x < 0) return {};
        v = v << 6 | uint32_t(x); bits += 6;
        if (bits >= 8) { bits -= 8; o.push_back(uint8_t(v >> bits)); }
    }
    return o;
}
std::string std_b64(const uint8_t* p, size_t n) { std::string s = b64url(p, n); for (auto& c : s) { if (c == '-') c = '+'; else if (c == '_') c = '/'; } while (s.size() % 4) s += '='; return s; }
Bytes hmac(const std::string& key, const Bytes& m) { unsigned int l = 32; Bytes o(32); HMAC(EVP_sha256(), key.data(), int(key.size()), m.data(), m.size(), o.data(), &l); return o; }

struct Key {
    EVP_PKEY* k = nullptr;
    Key() { k = EVP_EC_gen("P-256"); }
    ~Key() { EVP_PKEY_free(k); }
    Bytes point() const { size_t n = 0; EVP_PKEY_get_octet_string_param(k, "pub", nullptr, 0, &n); Bytes b(n, 0); EVP_PKEY_get_octet_string_param(k, "pub", b.data(), n, &n); return b; }
    Bytes spki() const { int n = i2d_PUBKEY(k, nullptr); Bytes b(static_cast<size_t>(n), 0); unsigned char* p = b.data(); i2d_PUBKEY(k, &p); return b; }
    std::string core_id() const { Bytes s = spki(); uint8_t d[32]; SHA256(s.data(), s.size(), d); return hex(d, 32); }
};

// The server side of one WebSocket, written by hand.
struct FakeServer {
    std::string accept_for(const std::string& key) {
        std::string s = key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
        uint8_t d[20]; SHA1(reinterpret_cast<const uint8_t*>(s.data()), s.size(), d);
        return std_b64(d, 20);
    }
    static Bytes frame(uint8_t op, const std::string& payload, bool fin = true) {
        Bytes f; f.push_back(uint8_t((fin ? 0x80 : 0) | op));
        size_t n = payload.size();
        if (n < 126) f.push_back(uint8_t(n));
        else if (n <= 0xFFFF) { f.push_back(126); f.push_back(uint8_t(n >> 8)); f.push_back(uint8_t(n)); }
        else { f.push_back(127); for (int i = 7; i >= 0; --i) f.push_back(uint8_t(uint64_t(n) >> (8 * i))); }
        f.insert(f.end(), payload.begin(), payload.end());
        return f;
    }
    // Parses client frames from raw bytes: returns (op, unmasked payload).
    static std::vector<std::pair<int, std::string>> client_frames(const std::string& raw, bool& all_masked) {
        std::vector<std::pair<int, std::string>> out; size_t i = 0; all_masked = true;
        while (i + 2 <= raw.size()) {
            uint8_t b0 = uint8_t(raw[i]), b1 = uint8_t(raw[i + 1]); i += 2;
            if (!(b1 & 0x80)) all_masked = false;
            uint64_t len = b1 & 0x7F;
            if (len == 126) { len = uint64_t(uint8_t(raw[i])) << 8 | uint8_t(raw[i + 1]); i += 2; }
            else if (len == 127) { len = 0; for (int k = 0; k < 8; ++k) len = len << 8 | uint8_t(raw[i + k]); i += 8; }
            uint8_t m[4] = {0, 0, 0, 0};
            if (b1 & 0x80) { std::memcpy(m, raw.data() + i, 4); i += 4; }
            std::string p = raw.substr(i, size_t(len)); i += size_t(len);
            for (size_t k = 0; k < p.size(); ++k) p[k] = char(p[k] ^ m[k & 3]);
            out.push_back({b0 & 0x0F, p});
        }
        return out;
    }
};

std::string take(fcc_session* s) { std::string o(fcc_session_output_size(s), '\0'); size_t n = fcc_session_take_output(s, reinterpret_cast<uint8_t*>(o.data()), o.size()); o.resize(n); return o; }
void feed(fcc_session* s, const Bytes& b) { fcc_session_feed(s, b.data(), b.size()); }
void feed(fcc_session* s, const std::string& b) { fcc_session_feed(s, reinterpret_cast<const uint8_t*>(b.data()), b.size()); }
std::vector<fcc_event> events(fcc_session* s, std::vector<std::string>* jsons = nullptr, std::vector<Bytes>* datas = nullptr) {
    std::vector<fcc_event> v; fcc_event e;
    while (fcc_session_next_event(s, &e)) { v.push_back(e); if (jsons) jsons->push_back(e.json ? std::string(e.json, e.json_len) : ""); if (datas) datas->push_back(e.data ? Bytes(e.data, e.data + e.data_len) : Bytes()); }
    return v;
}

// Does the WebSocket upgrade of s and returns the request head.
std::string upgrade(fcc_session* s, FakeServer& srv, const std::string& path, const std::string& proto) {
    std::string req = take(s);
    size_t k = req.find("Sec-WebSocket-Key: ");
    std::string key = k == std::string::npos ? "" : req.substr(k + 19, req.find("\r\n", k) - k - 19);
    std::string resp = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " +
                       srv.accept_for(key) + "\r\nSec-WebSocket-Protocol: " + proto + "\r\n\r\n";
    feed(s, resp);
    (void)path;
    return req;
}

const uint8_t kExporter[32] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32};

void test_helpers() {
    char code[13];
    CHECK(fcc_normalize_pair_code("abcd-efgh-jk1o", code) == FCC_OK && std::string(code) == "ABCDEFGHJK10");
    CHECK(fcc_normalize_pair_code("ABCD EFGH JKIL", code) == FCC_OK && std::string(code) == "ABCDEFGHJK11");
    CHECK(fcc_normalize_pair_code("ABCD-EFGH-JK", code) == FCC_ERR_ARG);          // too short
    CHECK(fcc_normalize_pair_code("ABCD-EFGH-JKU1", code) == FCC_ERR_ARG);        // U is not Crockford
    CHECK(fcc_normalize_pair_code("ABCD-EFGH-JK1!", code) == FCC_ERR_ARG);
    Key k;
    Bytes pt = k.point();
    CHECK(pt.size() == 65 && pt[0] == 4);
    uint8_t spki[91];
    CHECK(fcc_spki_from_p256(pt.data(), spki) == FCC_OK && Bytes(spki, spki + 91) == k.spki());
    char id[65];
    CHECK(fcc_core_id_from_p256(pt.data(), id) == FCC_OK && std::string(id) == k.core_id());
    Bytes bad = pt; bad[0] = 2;
    CHECK(fcc_core_id_from_p256(bad.data(), id) == FCC_ERR_ARG);
}

void test_pin() {
    Key server, other;
    fcc_session* s = fcc_control_new("core.local", server.core_id().c_str());
    CHECK(fcc_session_tls_ready(s, other.point().data(), kExporter) == FCC_ERR_PIN);
    CHECK(fcc_session_is_done(s));
    fcc_session_free(s);
    s = fcc_control_new("core.local", server.core_id().c_str());
    Bytes sp = server.spki();
    CHECK(fcc_session_tls_ready_spki(s, sp.data(), sp.size(), kExporter) == FCC_OK);
    CHECK(std::string(fcc_session_core_id(s)) == server.core_id());
    fcc_session_free(s);
}

fcc_session* ready_control(Key& server, FakeServer& srv, std::string& nonce_b64, bool pin = true) {
    fcc_session* s = fcc_control_new("core.local", pin ? server.core_id().c_str() : nullptr);
    CHECK(fcc_session_tls_ready(s, server.point().data(), kExporter) == FCC_OK);
    std::string req = upgrade(s, srv, "/control", "fidenne-core.1");
    CHECK(req.rfind("GET /control HTTP/1.1\r\n", 0) == 0);
    CHECK(req.find("Host: core.local\r\n") != std::string::npos);
    CHECK(req.find("Sec-WebSocket-Protocol: fidenne-core.1\r\n") != std::string::npos);
    CHECK(req.find("Sec-WebSocket-Version: 13\r\n") != std::string::npos);
    uint8_t nonce[32]; for (int i = 0; i < 32; ++i) nonce[i] = uint8_t(100 + i);
    nonce_b64 = b64url(nonce, 32);
    json hello = {{"type", "hello"}, {"protocol", "fidenne-core.1"}, {"core_id", server.core_id()}, {"nonce", nonce_b64}, {"pairing_open", true}};
    // fed one byte at a time to prove the parser keeps state
    Bytes f = FakeServer::frame(1, hello.dump());
    for (uint8_t b : f) fcc_session_feed(s, &b, 1);
    std::vector<std::string> js;
    auto ev = events(s, &js);
    CHECK(ev.size() == 1 && ev[0].type == FCC_EV_READY);
    CHECK(!js.empty() && json::parse(js[0], nullptr, false).value("nonce", "") == nonce_b64);
    return s;
}

void test_request_reply_artwork() {
    Key server; FakeServer srv; std::string nonce;
    fcc_session* s = ready_control(server, srv, nonce);
    int64_t id1 = 0, id2 = 0;
    CHECK(fcc_control_request(s, "library.browse", "{\"section\":\"albums\",\"limit\":2}", &id1) == FCC_OK);
    CHECK(fcc_control_request(s, "library.artwork", "{\"artwork_hash\":\"ab\",\"size\":\"thumb_256\"}", &id2) == FCC_OK);
    CHECK(id1 > 0 && id2 == id1 + 1);
    CHECK(fcc_control_request(s, "x", "[1]", &id2) == FCC_ERR_ARG);          // args must be an object
    CHECK(fcc_control_request(s, "x", "{bad", &id2) == FCC_ERR_ARG);
    bool masked = false;
    auto frames = FakeServer::client_frames(take(s), masked);
    CHECK(masked && frames.size() == 2);
    json r1 = json::parse(frames[0].second, nullptr, false);
    CHECK(r1.value("cmd", "") == "library.browse" && r1["args"].value("limit", 0) == 2 && r1.value("id", int64_t(0)) == id1);
    // reply 1, then artwork reply + binary frame split into two fragments
    feed(s, FakeServer::frame(1, json({{"id", id1}, {"result", "ok"}, {"data", {{"items", json::array()}}}}).dump()));
    feed(s, FakeServer::frame(1, json({{"id", id1 + 1}, {"result", "ok"}, {"data", {{"bytes", 5}, {"binary_follows", true}}}}).dump()));
    std::vector<std::string> js; std::vector<Bytes> ds;
    auto ev = events(s, &js, &ds);
    CHECK(ev.size() == 1 && ev[0].type == FCC_EV_REPLY && ev[0].request_id == id1);   // artwork waits for its binary
    feed(s, FakeServer::frame(9, "pi"));                                                // ping in the middle
    feed(s, FakeServer::frame(2, "IM", false));
    feed(s, FakeServer::frame(0, "AGE", true));
    js.clear(); ds.clear();
    ev = events(s, &js, &ds);
    CHECK(ev.size() == 1 && ev[0].type == FCC_EV_REPLY && ev[0].request_id == id1 + 1 && ds[0] == Bytes({'I', 'M', 'A', 'G', 'E'}));
    frames = FakeServer::client_frames(take(s), masked);
    CHECK(frames.size() == 1 && frames[0].first == 0xA && frames[0].second == "pi");   // pong
    // a refused reply is a reply too
    int64_t id3 = 0;
    fcc_control_request(s, "core.info", "{}", &id3);
    take(s);
    feed(s, FakeServer::frame(1, json({{"id", id3}, {"result", "refused"}, {"code", "rate_limited"}}).dump()));
    js.clear();
    ev = events(s, &js);
    CHECK(ev.size() == 1 && json::parse(js[0], nullptr, false).value("code", "") == "rate_limited");
    // server close
    feed(s, FakeServer::frame(8, std::string("\x03\xe8", 2)));
    ev = events(s);
    CHECK(ev.size() == 1 && ev[0].type == FCC_EV_CLOSED && fcc_session_is_done(s));
    frames = FakeServer::client_frames(take(s), masked);
    CHECK(frames.size() == 1 && frames[0].first == 8);
    fcc_session_free(s);
}

void test_pairing() {
    for (int variant = 0; variant < 3; ++variant) {
        Key server, device; FakeServer srv; std::string nonce;
        fcc_session* s = ready_control(server, srv, nonce, false);
        Bytes dp = device.point();
        CHECK(fcc_control_pair(s, "abcd-efgh-jk1o", dp.data()) == FCC_OK);
        bool masked; auto frames = FakeServer::client_frames(take(s), masked);
        CHECK(frames.size() == 1);
        json req = json::parse(frames[0].second, nullptr, false);
        CHECK(req.value("cmd", "") == "pair");
        Bytes pub = b64url_dec(req["args"].value("device_pub", ""));
        CHECK(pub == device.spki());
        Bytes m = {'f', 'i', 'd', 'e', 'n', 'n', 'e', '-', 'p', 'a', 'i', 'r', '-', 'c', '1'};
        m.insert(m.end(), kExporter, kExporter + 32); m.insert(m.end(), pub.begin(), pub.end());
        CHECK(b64url_dec(req["args"].value("proof", "")) == hmac("ABCDEFGHJK10", m));
        std::string dev_id = "0123456789abcdefghjkmnpqrs";
        std::string l2 = "fidenne-pair-s1";
        Bytes sm(l2.begin(), l2.end());
        sm.insert(sm.end(), kExporter, kExporter + 32);
        std::string cid = server.core_id();
        sm.insert(sm.end(), cid.begin(), cid.end()); sm.insert(sm.end(), dev_id.begin(), dev_id.end());
        Bytes sp = hmac("ABCDEFGHJK10", sm);
        if (variant == 1) sp[0] ^= 1;                                   // forged server proof
        std::string reply_core = variant == 2 ? std::string(64, 'a') : cid;   // core_id that is not the TLS key
        feed(s, FakeServer::frame(1, json({{"id", req["id"]}, {"result", "ok"}, {"data", {{"device_id", dev_id}, {"token", "tok"}, {"core_id", reply_core}, {"server_proof", b64url(sp.data(), 32)}}}}).dump()));
        std::vector<std::string> js;
        auto ev = events(s, &js);
        if (variant == 0) {
            CHECK(ev.size() == 1 && ev[0].type == FCC_EV_PAIRED);
            json j = json::parse(js[0], nullptr, false);
            CHECK(j.value("device_id", "") == dev_id && j.value("token", "") == "tok" && j.value("core_id", "") == cid);
        } else {
            CHECK(ev.size() == 1 && ev[0].type == FCC_EV_FAILED && json::parse(js[0], nullptr, false).value("code", "") == "server_proof_invalid");
            CHECK(fcc_session_is_done(s));
        }
        fcc_session_free(s);
    }
    // a bad code never leaves the device
    Key server, device; FakeServer srv; std::string nonce;
    fcc_session* s = ready_control(server, srv, nonce, false);
    CHECK(fcc_control_pair(s, "short", device.point().data()) == FCC_ERR_ARG && fcc_session_output_size(s) == 0);
    fcc_session_free(s);
}

struct SignCtx { EVP_PKEY* k; Bytes seen; };
int sign_cb(void* ctx, const uint8_t* msg, size_t n, uint8_t* der, size_t* der_len) {
    auto* c = static_cast<SignCtx*>(ctx);
    c->seen.assign(msg, msg + n);
    EVP_MD_CTX* m = EVP_MD_CTX_new();
    size_t l = *der_len;
    int ok = EVP_DigestSignInit(m, nullptr, EVP_sha256(), nullptr, c->k) == 1 && EVP_DigestSign(m, der, &l, msg, n) == 1;
    EVP_MD_CTX_free(m);
    *der_len = l;
    return ok ? 0 : 1;
}

void test_auth() {
    Key server, device; FakeServer srv; std::string nonce;
    fcc_session* s = ready_control(server, srv, nonce);
    SignCtx ctx{device.k, {}};
    CHECK(fcc_control_auth(s, "dev", "tok", sign_cb, &ctx) == FCC_OK);
    Bytes expect = {'f', 'i', 'd', 'e', 'n', 'n', 'e', '-', 'a', 'u', 't', 'h', '-', 'v', '1'};
    Bytes nb = b64url_dec(nonce);
    expect.insert(expect.end(), nb.begin(), nb.end()); expect.insert(expect.end(), kExporter, kExporter + 32);
    CHECK(ctx.seen == expect);
    bool masked; auto frames = FakeServer::client_frames(take(s), masked);
    json req = json::parse(frames.at(0).second, nullptr, false);
    CHECK(req.value("cmd", "") == "auth" && req["args"].value("device_id", "") == "dev" && req["args"].value("token", "") == "tok");
    Bytes sig = b64url_dec(req["args"].value("sig", ""));
    EVP_MD_CTX* m = EVP_MD_CTX_new();
    CHECK(EVP_DigestVerifyInit(m, nullptr, EVP_sha256(), nullptr, device.k) == 1 && EVP_DigestVerify(m, sig.data(), sig.size(), expect.data(), expect.size()) == 1);
    EVP_MD_CTX_free(m);
    feed(s, FakeServer::frame(1, json({{"id", req["id"]}, {"result", "ok"}, {"data", {{"session_gen", 3}, {"core_id", server.core_id()}}}}).dump()));
    std::vector<std::string> js;
    auto ev = events(s, &js);
    CHECK(ev.size() == 1 && ev[0].type == FCC_EV_AUTHED && json::parse(js[0], nullptr, false).value("session_gen", 0) == 3);
    fcc_session_free(s);
    // refused auth comes back as a reply
    s = ready_control(server, srv, nonce);
    fcc_control_auth(s, "dev", "tok", sign_cb, &ctx);
    frames = FakeServer::client_frames(take(s), masked);
    req = json::parse(frames.at(0).second, nullptr, false);
    feed(s, FakeServer::frame(1, json({{"id", req["id"]}, {"result", "refused"}, {"code", "revoked"}}).dump()));
    js.clear();
    ev = events(s, &js);
    CHECK(ev.size() == 1 && ev[0].type == FCC_EV_REPLY && json::parse(js[0], nullptr, false).value("code", "") == "revoked");
    fcc_session_free(s);
}

void test_protocol_violations() {
    Key server; FakeServer srv; std::string nonce;
    // masked server frame
    fcc_session* s = ready_control(server, srv, nonce);
    Bytes f = FakeServer::frame(1, "{}"); f[1] |= 0x80; f.insert(f.begin() + 2, {0, 0, 0, 0});
    CHECK(fcc_session_feed(s, f.data(), f.size()) == FCC_ERR_PROTOCOL);
    auto ev = events(s);
    CHECK(!ev.empty() && ev.back().type == FCC_EV_FAILED && fcc_session_is_done(s));
    fcc_session_free(s);
    // wrong accept key
    s = fcc_control_new("h", server.core_id().c_str());
    fcc_session_tls_ready(s, server.point().data(), kExporter);
    take(s);
    std::string resp = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: AAAA\r\nSec-WebSocket-Protocol: fidenne-core.1\r\n\r\n";
    CHECK(fcc_session_feed(s, reinterpret_cast<const uint8_t*>(resp.data()), resp.size()) == FCC_ERR_PROTOCOL);
    fcc_session_free(s);
    // hello naming another core
    s = fcc_control_new("h", server.core_id().c_str());
    fcc_session_tls_ready(s, server.point().data(), kExporter);
    upgrade(s, srv, "/control", "fidenne-core.1");
    std::string hello = json({{"type", "hello"}, {"protocol", "fidenne-core.1"}, {"core_id", std::string(64, 'b')}, {"nonce", nonce}}).dump();
    f = FakeServer::frame(1, hello);
    CHECK(fcc_session_feed(s, f.data(), f.size()) == FCC_ERR_PROTOCOL);
    fcc_session_free(s);
    // a text message over 64 KiB
    s = ready_control(server, srv, nonce);
    f = FakeServer::frame(1, std::string(70000, 'x'));
    CHECK(fcc_session_feed(s, f.data(), f.size()) == FCC_ERR_PROTOCOL);
    fcc_session_free(s);
    // commands before READY
    s = fcc_control_new("h", server.core_id().c_str());
    int64_t id;
    CHECK(fcc_control_request(s, "core.info", "{}", &id) == FCC_ERR_STATE);
    fcc_session_free(s);
}

void test_stream_session() {
    Key server; FakeServer srv;
    fcc_session* s = fcc_stream_new("core.local", server.core_id().c_str(), "TICKET123");
    CHECK(fcc_session_tls_ready(s, server.point().data(), kExporter) == FCC_OK);
    std::string req = upgrade(s, srv, "/stream", "fidenne-stream.1");
    CHECK(req.rfind("GET /stream HTTP/1.1\r\n", 0) == 0 && req.find("Sec-WebSocket-Protocol: fidenne-stream.1\r\n") != std::string::npos);
    bool masked; auto frames = FakeServer::client_frames(take(s), masked);
    CHECK(frames.size() == 1 && json::parse(frames[0].second, nullptr, false).value("ticket", "") == "TICKET123");
    feed(s, FakeServer::frame(1, json({{"type", "stream.start"}, {"header_bytes", 0}, {"total_bytes", 6}}).dump()));
    feed(s, FakeServer::frame(2, "abc"));
    feed(s, FakeServer::frame(2, "def"));
    feed(s, FakeServer::frame(1, json({{"type", "stream.end"}, {"bytes", 6}, {"reason", "complete"}}).dump()));
    std::vector<std::string> js; std::vector<Bytes> ds;
    auto ev = events(s, &js, &ds);
    CHECK(ev.size() == 4 && ev[0].type == FCC_EV_STREAM_START && ev[1].type == FCC_EV_STREAM_DATA && ev[2].type == FCC_EV_STREAM_DATA && ev[3].type == FCC_EV_STREAM_END);
    CHECK(ds[1] == Bytes({'a', 'b', 'c'}) && json::parse(js[3], nullptr, false).value("reason", "") == "complete");
    CHECK(fcc_session_is_done(s));
    fcc_session_free(s);
}

// ---- decoder ----

Bytes make_wav(uint32_t rate, uint32_t ch, uint32_t bits, uint64_t frames, std::vector<int32_t>& samples) {
    drwav_data_format fmt{}; fmt.container = drwav_container_riff; fmt.format = DR_WAVE_FORMAT_PCM; fmt.channels = ch; fmt.sampleRate = rate; fmt.bitsPerSample = bits;
    void* mem = nullptr; size_t size = 0;
    drwav w;
    drwav_init_memory_write(&w, &mem, &size, &fmt, nullptr);
    samples.resize(size_t(frames * ch));
    for (uint64_t i = 0; i < frames; ++i) for (uint32_t c = 0; c < ch; ++c) samples[size_t(i * ch + c)] = int32_t(std::lround(std::sin(double(i) * 0.01 * (c + 1)) * 20000.0));
    std::vector<int16_t> s16(samples.begin(), samples.end());
    drwav_write_pcm_frames(&w, frames, s16.data());
    drwav_uninit(&w);
    Bytes out(static_cast<uint8_t*>(mem), static_cast<uint8_t*>(mem) + size);
    drwav_free(mem, nullptr);
    return out;
}

FLAC__StreamEncoderWriteStatus flac_write(const FLAC__StreamEncoder*, const FLAC__byte b[], size_t n, uint32_t, uint32_t, void* ctx) {
    auto* o = static_cast<Bytes*>(ctx); o->insert(o->end(), b, b + n); return FLAC__STREAM_ENCODER_WRITE_STATUS_OK;
}
Bytes make_flac(uint32_t rate, uint32_t ch, uint64_t frames, const std::vector<int32_t>& samples) {
    Bytes out;
    FLAC__StreamEncoder* e = FLAC__stream_encoder_new();
    FLAC__stream_encoder_set_channels(e, ch); FLAC__stream_encoder_set_bits_per_sample(e, 16); FLAC__stream_encoder_set_sample_rate(e, rate);
    FLAC__stream_encoder_set_total_samples_estimate(e, frames);
    FLAC__stream_encoder_init_stream(e, flac_write, nullptr, nullptr, nullptr, &out);
    FLAC__stream_encoder_process_interleaved(e, samples.data(), uint32_t(frames));
    FLAC__stream_encoder_finish(e);
    FLAC__stream_encoder_delete(e);
    return out;
}

// AIFF (16-bit big-endian) with a trailing ID3 chunk after the sound data,
// as ffmpeg writes it: a decoder that scans all chunks would seek back.
Bytes make_aiff(uint32_t ch, uint64_t frames, const std::vector<int32_t>& samples) {
    auto be32 = [](Bytes& b, uint32_t v) { for (int i = 3; i >= 0; --i) b.push_back(uint8_t(v >> (8 * i))); };
    auto be16 = [](Bytes& b, uint16_t v) { b.push_back(uint8_t(v >> 8)); b.push_back(uint8_t(v)); };
    Bytes comm, ssnd, id3;
    be16(comm, uint16_t(ch)); be32(comm, uint32_t(frames)); be16(comm, 16);
    const uint8_t r44100[10] = {0x40, 0x0E, 0xAC, 0x44, 0, 0, 0, 0, 0, 0};
    comm.insert(comm.end(), r44100, r44100 + 10);
    be32(ssnd, 0); be32(ssnd, 0);
    for (uint64_t i = 0; i < frames * ch; ++i) be16(ssnd, uint16_t(int16_t(samples[size_t(i)])));
    id3 = {'I', 'D', '3', 4, 0, 0, 0, 0, 0, 0};
    Bytes body = {'A', 'I', 'F', 'F'};
    auto chunk = [&](const char* id, const Bytes& c) { body.insert(body.end(), id, id + 4); be32(body, uint32_t(c.size())); body.insert(body.end(), c.begin(), c.end()); if (c.size() & 1) body.push_back(0); };
    chunk("COMM", comm); chunk("SSND", ssnd); chunk("ID3 ", id3);
    Bytes out = {'F', 'O', 'R', 'M'};
    be32(out, uint32_t(body.size()));
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

// Writes data in small pieces from one thread while reading PCM on this one.
std::vector<float> decode_all(const char* codec, const Bytes& data, fcc_pcm_format& fmt, uint32_t& status_out) {
    fcc_decoder* d = fcc_decoder_new(codec, 16384);
    std::vector<float> pcm;
    if (!d) { status_out = FCC_ERR_UNSUPPORTED; return pcm; }
    std::thread writer([&] {
        size_t off = 0;
        while (off < data.size()) {
            size_t taken = 0;
            fcc_decoder_write(d, data.data() + off, std::min<size_t>(3001, data.size() - off), &taken);
            off += taken;
            if (!taken) std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
        fcc_decoder_end_input(d);
    });
    std::vector<float> buf(2 * 1024);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    for (;;) {
        uint32_t got = 0;
        uint32_t st = fcc_decoder_read_f32(d, buf.data(), 1024, &got);
        if (st == FCC_OK) { if (fcc_decoder_format(d, &fmt) == FCC_OK) pcm.insert(pcm.end(), buf.begin(), buf.begin() + got * fmt.channels); continue; }
        if (st == FCC_AGAIN && std::chrono::steady_clock::now() < deadline) { std::this_thread::sleep_for(std::chrono::microseconds(200)); continue; }
        status_out = st;
        break;
    }
    writer.join();
    fcc_decoder_format(d, &fmt);
    fcc_decoder_free(d);
    return pcm;
}

void test_decoder() {
    CHECK(fcc_decoder_supports("flac") && fcc_decoder_supports("wav") && fcc_decoder_supports("aiff") && fcc_decoder_supports("mp3"));
    CHECK(!fcc_decoder_supports("alac") && !fcc_decoder_supports("dsf"));
    CHECK(fcc_decoder_new("alac", 0) == nullptr);
    std::vector<int32_t> s;
    const uint64_t frames = 44100 * 3 + 17;
    Bytes wav = make_wav(44100, 2, 16, frames, s);
    fcc_pcm_format fmt{}; uint32_t st = 0;
    auto pcm = decode_all("wav", wav, fmt, st);
    CHECK(st == FCC_ERR_CLOSED && fmt.rate_hz == 44100 && fmt.channels == 2 && fmt.bits == 16 && fmt.total_frames == frames);
    CHECK(pcm.size() == frames * 2);
    bool same = pcm.size() == s.size();
    for (size_t i = 0; same && i < s.size(); ++i) same = std::fabs(pcm[i] - float(s[i]) / 32768.f) < 1e-6f;
    CHECK(same);
    // original seek: header (44 bytes) + data from a frame-aligned byte; decode stops at EOF
    const size_t hdr = 44, skip_frames = 44100;
    Bytes spliced(wav.begin(), wav.begin() + hdr);
    spliced.insert(spliced.end(), wav.begin() + hdr + skip_frames * 4, wav.end());
    pcm = decode_all("wav", spliced, fmt, st);
    CHECK(st == FCC_ERR_CLOSED && pcm.size() == (frames - skip_frames) * 2);
    CHECK(!pcm.empty() && std::fabs(pcm[0] - float(s[skip_frames * 2]) / 32768.f) < 1e-6f);
    // FLAC, whole and spliced at a frame boundary
    Bytes flac = make_flac(48000, 2, frames, s);
    pcm = decode_all("flac", flac, fmt, st);
    CHECK(st == FCC_ERR_CLOSED && fmt.rate_hz == 48000 && fmt.channels == 2 && fmt.bits == 16 && fmt.total_frames == frames);
    CHECK(pcm.size() == frames * 2);
    same = pcm.size() == s.size();
    for (size_t i = 0; same && i < s.size(); ++i) same = std::fabs(pcm[i] - float(s[i]) / 32768.f) < 1e-6f;
    CHECK(same);
    // find the first two frame sync codes after the metadata (fixed 4096-frame blocks)
    size_t meta_end = 4; for (;;) { bool last = flac[meta_end] & 0x80; uint32_t len = flac[meta_end + 1] << 16 | flac[meta_end + 2] << 8 | flac[meta_end + 3]; meta_end += 4 + len; if (last) break; }
    size_t second = 0;
    for (size_t i = meta_end + 2; i + 1 < flac.size(); ++i) if (flac[i] == 0xFF && (flac[i + 1] & 0xFE) == 0xF8) { second = i; break; }
    CHECK(second > meta_end);
    Bytes fspl(flac.begin(), flac.begin() + meta_end);
    fspl.insert(fspl.end(), flac.begin() + second, flac.end());
    pcm = decode_all("flac", fspl, fmt, st);
    CHECK(st == FCC_ERR_CLOSED && pcm.size() == (frames - 4096) * 2);
    CHECK(!pcm.empty() && std::fabs(pcm[0] - float(s[4096 * 2]) / 32768.f) < 1e-6f);
    // AIFF with a trailing ID3 chunk (found by the e2e run against real files)
    Bytes aiff = make_aiff(2, frames, s);
    pcm = decode_all("aiff", aiff, fmt, st);
    CHECK(st == FCC_ERR_CLOSED && fmt.rate_hz == 44100 && fmt.channels == 2 && fmt.bits == 16);
    same = pcm.size() == s.size();
    for (size_t i = 0; same && i < s.size(); ++i) same = std::fabs(pcm[i] - float(s[i]) / 32768.f) < 1e-6f;
    CHECK(same);
    // a header that never parses ends as a decode error, not as a clean empty end
    Bytes riffjunk = {'R', 'I', 'F', 'F', 4, 0, 0, 0, 'W', 'A', 'V', 'E'};
    pcm = decode_all("wav", riffjunk, fmt, st);
    CHECK(st == FCC_ERR_DECODE && pcm.empty());
    // garbage
    Bytes junk(5000, 0x5A);
    pcm = decode_all("flac", junk, fmt, st);
    CHECK(st == FCC_ERR_DECODE && pcm.empty());
    // truncated: ends early, still closes cleanly with what was decodable
    Bytes cut(flac.begin(), flac.begin() + flac.size() / 2);
    pcm = decode_all("flac", cut, fmt, st);
    CHECK(st == FCC_ERR_CLOSED && pcm.size() < frames * 2 && pcm.size() > 0);
    // free while the decoder thread waits for input does not hang
    fcc_decoder* d = fcc_decoder_new("flac", 0);
    size_t t; fcc_decoder_write(d, flac.data(), 100, &t);
    fcc_decoder_free(d);
    CHECK(true);
}

} // namespace

int main() {
    test_helpers();
    test_pin();
    test_request_reply_artwork();
    test_pairing();
    test_auth();
    test_protocol_violations();
    test_stream_session();
    test_decoder();
    std::printf("fcc unit: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
