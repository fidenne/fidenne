// SPDX-FileCopyrightText: 2026 The Aural Authors
// SPDX-License-Identifier: Apache-2.0

// The sans-I/O control and stream sessions (src/fcc_session.cpp) against server JSON, with no network and no TLS: the
// server's bytes are fed straight into the session. Taken from the Windows app's security card (CORE-P1, CORE-P2,
// 2026-12-21), where it pinned the same fixes against its vendored copy. Groups:
//   normal  - valid messages and refusals (the behaviour before the hardening, except stream.end, which now needs
//             "bytes" equal to the bytes received before it counts as complete);
//   hostile - the hardening: the pinned review inputs that used to end the process (a non-boolean binary_follows
//             aborts under JSON_NOEXCEPTION; a deeply nested reply exhausts the stack), the 32-level depth limit, and
//             the sign-in reply reduced to its documented scalar fields;
//   contract - the stream-end contract, server pushes (FCC_EV_EVENT, PROTOCOL §6), pairing by approval
//             (pair.request + pair.reveal, commit-reveal SAS, §7.3), feature gating (§8.4) and app strings that are
//             not UTF-8;
//   vectors  - the Core's golden vectors (tests/contract/*.json, contract v1.1) for every word this library speaks;
//             built only when the build sees that directory (FCC_CONTRACT_DIR), so a vendored copy skips it.
// Every hostile input must end in an event, never in a crash. `fcc-session-tests <group|case>` runs a part.
#include "fidenne_core_client.h"
#include "fcc_crypto.hpp"
#include "fcc_hello.hpp"
#include "fcc_proto.hpp"
#include "json.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using json = nlohmann::json;

namespace {

int failures = 0;
int checks = 0;
#define CHECK(expr) do { ++checks; if (!(expr)) { std::printf("FAIL line %d: %s\n", __LINE__, #expr); ++failures; } } while (0)

struct Event {
    uint32_t type = FCC_EV_NONE;
    int64_t id = 0;
    std::string json, data;
};

const uint8_t* test_point() {
    static uint8_t p[65];
    p[0] = 4;
    for (int i = 1; i < 65; ++i) p[i] = uint8_t(i);
    return p;
}

int test_sign(void*, const uint8_t*, size_t, uint8_t* der, size_t* der_len) {
    const size_t n = *der_len < 70 ? *der_len : 70;
    std::memset(der, 0x30, n);
    *der_len = n;
    return 0;
}

void put_frame(std::string& o, uint8_t first, const std::string& p) {
    const size_t n = p.size();
    o.push_back(char(first));
    if (n < 126) o.push_back(char(n));
    else if (n <= 0xFFFF) { o.push_back(char(126)); o.push_back(char(n >> 8)); o.push_back(char(n & 0xFF)); }
    else { o.push_back(char(127)); for (int i = 7; i >= 0; --i) o.push_back(char((uint64_t(n) >> (8 * i)) & 0xFF)); }
    o += p;
}

const char* kPairCode = "0123-4567-89AB";   // normalizes to 0123456789AB

// One session up to an open WebSocket, fed by the test as the server.
struct Client {
    fcc_session* s = nullptr;
    std::vector<Event> ev;
    uint32_t last = FCC_OK;
    bool stream = false;

    explicit Client(bool is_stream = false, bool pinned = false) : stream(is_stream) {
        char id[65];
        fcc_core_id_from_p256(test_point(), id);
        s = stream ? fcc_stream_new("core.test", id, "ticket-abc") : fcc_control_new("core.test", pinned ? id : nullptr);
        uint8_t ex[32];
        std::memset(ex, 7, sizeof ex);
        CHECK(s && fcc_session_tls_ready(s, test_point(), ex) == FCC_OK);
        const std::string req = take_output();
        const size_t k = req.find("Sec-WebSocket-Key: ");
        const std::string key = req.substr(k + 19, req.find("\r\n", k) - (k + 19));
        const std::string g = key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
        const auto h = fcc::sha1(reinterpret_cast<const uint8_t*>(g.data()), g.size());
        feed("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " +
             fcc::base64_std(h.data(), 20) + "\r\nSec-WebSocket-Protocol: " + (stream ? "fidenne-stream.1" : "fidenne-core.1") +
             "\r\n\r\n");
        take_output();
    }
    ~Client() { fcc_session_free(s); }
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    std::string core_id() const { return fcc_session_core_id(s); }
    std::string take_output() {
        std::string o;
        uint8_t buf[4096];
        while (size_t n = fcc_session_take_output(s, buf, sizeof buf)) o.append(reinterpret_cast<char*>(buf), n);
        return o;
    }
    void drain() {
        fcc_event e;
        while (fcc_session_next_event(s, &e)) {
            Event x;
            x.type = e.type;
            x.id = e.request_id;
            if (e.json) x.json.assign(e.json, e.json_len);
            if (e.data) x.data.assign(reinterpret_cast<const char*>(e.data), e.data_len);
            ev.push_back(std::move(x));
        }
    }
    uint32_t feed(const std::string& b, bool bytewise = false) {
        if (bytewise) {
            for (size_t i = 0; i < b.size(); ++i) last = fcc_session_feed(s, reinterpret_cast<const uint8_t*>(b.data()) + i, 1);
        } else {
            last = fcc_session_feed(s, reinterpret_cast<const uint8_t*>(b.data()), b.size());
        }
        drain();
        return last;
    }
    uint32_t text(const std::string& m, bool bytewise = false) { std::string f; put_frame(f, 0x81, m); return feed(f, bytewise); }
    uint32_t binary(const std::string& m) { std::string f; put_frame(f, 0x82, m); return feed(f); }
    std::string hello_json() const {
        return "{\"type\":\"hello\",\"protocol\":\"fidenne-core.1\",\"core_id\":\"" + core_id() +
               "\",\"nonce\":\"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\"}";
    }
    void hello() { text(hello_json()); }
    // After hello: auth is request 1 (or pair, with `pair`), library.browse request 2. The same order as the review harness.
    void signed_in_flow(bool pair) {
        hello();
        if (pair) CHECK(fcc_control_pair(s, kPairCode, test_point()) == FCC_OK);
        else CHECK(fcc_control_auth(s, "dev", "tok", &test_sign, nullptr) == FCC_OK);
        int64_t id = 0;
        CHECK(fcc_control_request(s, "library.browse", "{\"limit\":100}", &id) == FCC_OK && id == 2);
        take_output();
        drain();
        ev.clear();
    }
    bool done() const { return fcc_session_is_done(s) != 0; }
    const Event* back() const { return ev.empty() ? nullptr : &ev.back(); }
    bool failed_with(const char* code) const {
        const Event* e = back();
        return e && e->type == FCC_EV_FAILED && e->json == std::string("{\"code\":\"") + code + "\"}" && done();
    }
};

std::string brackets(int n) { return std::string(size_t(n), '[') + std::string(size_t(n), ']'); }
std::string objects(int n) {
    std::string s;
    for (int i = 0; i < n; ++i) s += "{\"a\":";
    s += "0";
    s += std::string(size_t(n), '}');
    return s;
}
std::string sha256_hex(const std::string& b) {
    const auto d = fcc::sha256(reinterpret_cast<const uint8_t*>(b.data()), b.size());
    return fcc::to_hex(d.data(), d.size());
}

// The valid server_proof for the test pairing: HMAC(code, "fidenne-pair-s1" || exporter || core_id || device_id).
std::string server_proof(const std::string& core_id, const std::string& device_id) {
    std::string m = "fidenne-pair-s1" + std::string(32, '\x07') + core_id + device_id;
    const auto h = fcc::hmac_sha256(reinterpret_cast<const uint8_t*>("0123456789AB"), 12,
                                    reinterpret_cast<const uint8_t*>(m.data()), m.size());
    return fcc::base64url(h.data(), h.size());
}

// ---------------------------------------------------------------------------------------------------------------------
// The review's inputs (format of its fuzz_session harness: one mode byte, then records [ctl][len16][payload]), rebuilt
// byte for byte and pinned by SHA-256 to the files it published.

std::string rec(uint8_t ctl, const std::string& payload) {
    std::string r(1, char(ctl));
    r.push_back(char(payload.size() >> 8));
    r.push_back(char(payload.size() & 0xFF));
    return r + payload;
}
std::string be64(uint64_t v) { std::string s; for (int i = 7; i >= 0; --i) s.push_back(char((v >> (8 * i)) & 0xFF)); return s; }

struct Poc { const char* name; std::string bytes; const char* sha256; };

std::vector<Poc> review_pocs() {
    return {
        {"p1_binary_follows_number_auth", std::string(1, '\x04') + rec(0, R"({"id":2,"result":"ok","data":{"binary_follows":1}})"),
         "507b56f83467fbc3d3dc1550dbf9fe35c22e83d2324827d9577bc5f019c87b29"},
        {"p1_binary_follows_string_pairing_unpinned", std::string(1, '\x0c') + rec(0, R"({"result":"ok","data":{"binary_follows":"x"}})"),
         "fb11cfa9d6e21ac8f09916272627fe7b3bca7f647e1fc162253487d6ac921eba"},
        {"p2_pair_reply_deep_30000", std::string(1, '\x0c') + rec(0, R"({"id":1,"result":"ok","data":)" + brackets(30000) + "}"),
         "c3fb8e9d0f623f96734192ff1350bad3af9a9cb504b2e71d65025e6b76fed142"},
        {"p2_pair_reply_deep_2000", std::string(1, '\x0c') + rec(0, R"({"id":1,"result":"ok","data":)" + brackets(2000) + "}"),
         "c3eef797c7050b17e6f1e9903b324ed69b60e4b4a0b3e91c7c19db520e8c4225"},
        {"p3_auth_reply_deep_30000", std::string(1, '\x04') + rec(0, R"({"id":1,"result":"ok","data":)" + brackets(30000) + "}"),
         "1e70429977d87e6ce07bf479346f50c2c9de41a7b59b230f41b0e4931eccd0c7"},
        {"p3_auth_reply_deep_2000", std::string(1, '\x04') + rec(0, R"({"id":1,"result":"ok","data":)" + brackets(2000) + "}"),
         "5c734521e02276db3834f3bd311a72a68a0d71cedba23313b42b812ea3f19dbf"},
        {"c1_text_over_64k_declared", std::string(1, '\x14') + "\x81\x7f" + be64(70000) + "{",
         "1b6dd50284a633f1dd13f5635166c7eb82537737373b1b0f9a4348967f75315a"},
        {"c2_binary_len_2p62", std::string(1, '\x15') + "\x82\x7f" + be64(uint64_t(1) << 62),
         "c3d8ee0202b911cf8d1eb8fffad76bd86102e9e9c4ca90ffbb7f6e41750d343c"},
        {"c3_hello_wrong_core", std::string(1, '\x00') + rec(0, R"({"type":"hello","protocol":"fidenne-core.1","core_id":")" +
                                std::string(64, 'f') + R"(","nonce":")" + std::string(43, 'A') + R"("})"),
         "56417a5ddc77c1702cf045ec13b0acb3f8d7e92fd2fbe951f5c01a01bf865dd4"},
        {"c4_plain_deep_reply_30000", std::string(1, '\x04') + rec(0, R"({"id":2,"result":"ok","data":)" + brackets(30000) + "}"),
         "f33e942b1c582bb576d45cf0c15544cf7d9f20bc46eb8a1f56751297d542df7f"},
    };
}

// Runs one input as the review harness does (the modes these inputs use: control or stream, pinned or not, hello + auth or
// pair, records or raw frames; not its raw-upgrade or bytewise modes). Returns the client before any close.
std::unique_ptr<Client> run_poc(const std::string& in) {
    const uint8_t mode = uint8_t(in[0]);
    const std::string d = in.substr(1);
    auto c = std::make_unique<Client>((mode & 1) != 0, (mode & 2) != 0);
    if (!c->stream && (mode & 4)) c->signed_in_flow((mode & 8) != 0);
    if ((mode & 0x30) == 0x10) { c->feed(d); return c; }
    static const uint8_t firsts[8] = {0x81, 0x82, 0x01, 0x80, 0x00, 0x89, 0x02, 0x88};
    std::string all;
    size_t i = 0;
    while (i + 3 <= d.size()) {
        const uint8_t ctl = uint8_t(d[i]);
        size_t len = size_t(uint8_t(d[i + 1])) << 8 | uint8_t(d[i + 2]);
        i += 3;
        if (len > d.size() - i) len = d.size() - i;
        put_frame(all, firsts[ctl & 7], d.substr(i, len));
        i += len;
    }
    c->feed(all);
    return c;
}

// --------------------------------------------------------------------------------------------------------- normal ---

void normal_hello_and_framing() {
    Client c;
    c.hello();
    CHECK(c.ev.size() == 1 && c.ev[0].type == FCC_EV_READY && c.ev[0].json == c.hello_json());

    CHECK(run_poc(review_pocs()[8].bytes)->failed_with("bad_hello"));   // c3: the hello names another core

    Client bad;
    bad.hello();
    CHECK(bad.text("{\"id\":") == FCC_ERR_PROTOCOL && bad.failed_with("bad_json"));
    Client arr;
    arr.hello();
    CHECK(arr.text("[1,2]") == FCC_ERR_PROTOCOL && arr.failed_with("bad_json"));

    CHECK(run_poc(review_pocs()[6].bytes)->failed_with("too_large"));   // c1: a control text frame declared over 64 KiB
    CHECK(run_poc(review_pocs()[7].bytes)->failed_with("too_large"));   // c2: a stream binary frame declared at 2^62

    // A reply split over a text frame and a continuation, and the same reply fed one byte at a time.
    for (bool bytewise : {false, true}) {
        Client f;
        f.signed_in_flow(false);
        const std::string reply = R"({"id":2,"result":"ok","data":{"items":[{"track_id":"t1","title":"x"}],"next_cursor":""}})";
        std::string frames;
        put_frame(frames, 0x01, reply.substr(0, 20));
        put_frame(frames, 0x80, reply.substr(20));
        CHECK(f.feed(frames, bytewise) == FCC_OK);
        CHECK(f.ev.size() == 1 && f.ev[0].type == FCC_EV_REPLY && f.ev[0].id == 2 && f.ev[0].json == reply && !f.done());
    }

    // An ordinary reply that nests a few levels.
    Client n;
    n.signed_in_flow(false);
    const std::string nested = R"({"id":2,"result":"ok","data":{"items":[{"tags":[["a","b"],{"k":[1,2,{"x":null}]}]}]}})";
    n.text(nested);
    CHECK(n.ev.size() == 1 && n.ev[0].type == FCC_EV_REPLY && n.ev[0].json == nested);
}

void normal_binary_follows() {
    {   // true: the reply waits for its binary frame, then both arrive together
        Client c;
        c.signed_in_flow(false);
        const std::string head = R"({"id":2,"result":"ok","data":{"binary_follows":true,"mime":"image/jpeg"}})";
        c.text(head);
        CHECK(c.ev.empty() && !c.done());
        const std::string art("\xff\xd8\xff\xe0JJJJ", 8);
        c.binary(art);
        CHECK(c.ev.size() == 1 && c.ev[0].type == FCC_EV_REPLY && c.ev[0].id == 2 && c.ev[0].json == head && c.ev[0].data == art);
    }
    {   // false: an ordinary reply
        Client c;
        c.signed_in_flow(false);
        const std::string r = R"({"id":2,"result":"ok","data":{"binary_follows":false}})";
        c.text(r);
        CHECK(c.ev.size() == 1 && c.ev[0].type == FCC_EV_REPLY && c.ev[0].id == 2 && c.ev[0].json == r && c.ev[0].data.empty());
    }
    {   // true without an id: delivered with id 0
        Client c;
        c.signed_in_flow(false);
        const std::string r = R"({"result":"ok","data":{"binary_follows":true}})";
        c.text(r);
        CHECK(c.ev.empty());
        c.binary("B");
        CHECK(c.ev.size() == 1 && c.ev[0].type == FCC_EV_REPLY && c.ev[0].id == 0 && c.ev[0].data == "B");
    }
    {   // only an "ok" reply announces a binary frame
        Client c;
        c.signed_in_flow(false);
        const std::string r = R"({"id":2,"result":"refused","code":"x","data":{"binary_follows":true}})";
        c.text(r);
        CHECK(c.ev.size() == 1 && c.ev[0].type == FCC_EV_REPLY && c.ev[0].json == r);
    }
    {   // a text frame where the binary frame was due, and a binary frame nobody announced
        Client c;
        c.signed_in_flow(false);
        c.text(R"({"id":2,"result":"ok","data":{"binary_follows":true}})");
        CHECK(c.text(R"({"id":3,"result":"ok"})") == FCC_ERR_PROTOCOL && c.failed_with("binary_expected"));
        Client u;
        u.signed_in_flow(false);
        CHECK(u.binary("x") == FCC_ERR_PROTOCOL && u.failed_with("unexpected_binary"));
    }
}

void normal_sign_in() {
    {   // the documented reply: {"session_gen","core_id"} as the server sent it (keys in nlohmann's sorted order)
        Client c;
        c.signed_in_flow(false);
        c.text(R"({"id":1,"result":"ok","data":{"session_gen":3,"core_id":")" + c.core_id() + "\"}}");
        CHECK(c.ev.size() == 1 && c.ev[0].type == FCC_EV_AUTHED && c.ev[0].id == 1 &&
              c.ev[0].json == "{\"core_id\":\"" + c.core_id() + "\",\"session_gen\":3}");
        // signed in: the next reply is an ordinary one
        c.text(R"({"id":2,"result":"ok","data":{}})");
        CHECK(c.ev.size() == 2 && c.ev[1].type == FCC_EV_REPLY && c.ev[1].id == 2);
    }
    {   // no data: an empty object
        Client c;
        c.signed_in_flow(false);
        c.text(R"({"id":1,"result":"ok"})");
        CHECK(c.ev.size() == 1 && c.ev[0].type == FCC_EV_AUTHED && c.ev[0].json == "{}");
    }
    {   // refused: the whole reply
        Client c;
        c.signed_in_flow(false);
        const std::string r = R"({"id":1,"result":"refused","code":"bad_token"})";
        c.text(r);
        CHECK(c.ev.size() == 1 && c.ev[0].type == FCC_EV_REPLY && c.ev[0].id == 1 && c.ev[0].json == r && !c.done());
    }
}

void normal_pairing() {
    {   // a valid proof: paired with the three fields
        Client c;
        c.signed_in_flow(true);
        const std::string core = c.core_id();
        c.text(R"({"id":1,"result":"ok","data":{"device_id":"d1","token":"tok","core_id":")" + core +
               R"(","server_proof":")" + server_proof(core, "d1") + "\"}}");
        CHECK(c.ev.size() == 1 && c.ev[0].type == FCC_EV_PAIRED &&
              c.ev[0].json == "{\"core_id\":\"" + core + "\",\"device_id\":\"d1\",\"token\":\"tok\"}" && !c.done());
    }
    {   // a wrong proof, a missing data, a data that is not an object: the session ends
        const std::string core = Client().core_id();
        for (const std::string& body : {
                 R"({"id":1,"result":"ok","data":{"device_id":"d1","token":"tok","core_id":")" + core +
                     R"(","server_proof":")" + server_proof(core, "d2") + "\"}}",
                 std::string(R"({"id":1,"result":"ok"})"),
                 std::string(R"({"id":1,"result":"ok","data":[1,2]})"),
                 std::string(R"({"id":1,"result":"ok","data":"x"})")}) {
            Client c;
            c.signed_in_flow(true);
            c.text(body);
            CHECK(c.failed_with("server_proof_invalid"));
        }
    }
    {   // refused: the whole reply, and the session stays open
        Client c;
        c.signed_in_flow(true);
        const std::string r = R"({"id":1,"result":"refused","code":"unauthenticated"})";
        c.text(r);
        CHECK(c.ev.size() == 1 && c.ev[0].type == FCC_EV_REPLY && c.ev[0].id == 1 && c.ev[0].json == r && !c.done());
    }
}

void normal_stream() {
    Client c(true);
    const std::string start = R"({"type":"stream.start","actual_start_ms":0,"actual_start_frame":0})";
    c.text(start);
    c.binary("fLaC");
    c.text(R"({"type":"stream.notice"})");   // unknown notices are ignored
    const std::string end = R"({"type":"stream.end","bytes":4,"reason":"complete"})";
    c.text(end);
    CHECK(c.ev.size() == 3 && c.ev[0].type == FCC_EV_STREAM_START && c.ev[0].json == start &&
          c.ev[1].type == FCC_EV_STREAM_DATA && c.ev[1].data == "fLaC" && c.ev[2].type == FCC_EV_STREAM_END &&
          c.ev[2].json == end && c.done());
}

// -------------------------------------------------------------------------------------------------------- hostile ---

void hostile_review_inputs() {
    const auto pocs = review_pocs();
    for (const auto& p : pocs) CHECK(sha256_hex(p.bytes) == p.sha256);

    {   // p1: a number where a boolean is due, after sign-in was asked: an ordinary reply, no wait for a binary frame
        auto pc = run_poc(pocs[0].bytes);
        Client& c = *pc;
        CHECK(c.ev.size() == 1 && c.ev[0].type == FCC_EV_REPLY && c.ev[0].id == 2 &&
              c.ev[0].json == pocs[0].bytes.substr(4) && !c.done());
        CHECK(c.binary("x") == FCC_ERR_PROTOCOL && c.failed_with("unexpected_binary"));
    }
    {   // p1: a string, unpinned pairing pending, no id
        auto c = run_poc(pocs[1].bytes);
        CHECK(c->ev.size() == 1 && c->ev[0].type == FCC_EV_REPLY && c->ev[0].id == 0 && !c->done());
    }
    // p2, p3, c4: deeper than 32 levels, whichever reply it is (pairing, sign-in, ordinary): refused before any copy or dump
    for (size_t i : {size_t(2), size_t(3), size_t(4), size_t(5), size_t(9)}) {
        auto c = run_poc(pocs[i].bytes);
        CHECK(c->last == FCC_ERR_PROTOCOL && c->failed_with("bad_json"));
        if (!c->failed_with("bad_json")) std::printf("  input %s\n", pocs[i].name);
    }
}

void hostile_binary_follows_types() {
    for (const char* v : {"1", "0", "\"x\"", "\"true\"", "null", "[]", "[true]", "{}", "1.5", "-1"}) {
        Client c;
        c.signed_in_flow(false);
        const std::string r = std::string(R"({"id":2,"result":"ok","data":{"binary_follows":)") + v + "}}";
        CHECK(c.text(r) == FCC_OK);
        CHECK(c.ev.size() == 1 && c.ev[0].type == FCC_EV_REPLY && c.ev[0].id == 2 && c.ev[0].json == r && !c.done());
    }
}

void hostile_depth_limit() {
    // Whole-message nesting N: the reply object, then N-1 arrays or objects inside "data". 32 passes, 33 is refused.
    for (int kind = 0; kind < 2; ++kind) {
        for (int total : {2, 31, 32, 33, 34, 200}) {
            Client c;
            c.signed_in_flow(false);
            const std::string inner = kind == 0 ? brackets(total - 1) : objects(total - 1);
            const std::string r = R"({"id":2,"result":"ok","data":)" + inner + "}";
            c.text(r);
            if (total <= 32) CHECK(c.ev.size() == 1 && c.ev[0].type == FCC_EV_REPLY && c.ev[0].json == r && !c.done());
            else CHECK(c.failed_with("bad_json"));
        }
    }
    {   // sign-in reply: 32 levels pass (deep part dropped), 33 refused
        Client ok;
        ok.signed_in_flow(false);
        ok.text(R"({"id":1,"result":"ok","data":{"session_gen":1,"core_id":"c","x":)" + brackets(30) + "}}");
        CHECK(ok.ev.size() == 1 && ok.ev[0].type == FCC_EV_AUTHED && ok.ev[0].json == R"({"core_id":"c","session_gen":1})");
        Client deep;
        deep.signed_in_flow(false);
        deep.text(R"({"id":1,"result":"ok","data":{"session_gen":1,"core_id":"c","x":)" + brackets(31) + "}}");
        CHECK(deep.failed_with("bad_json"));
    }
    {   // pairing reply at 33 levels; hello at 33 levels
        Client p;
        p.signed_in_flow(true);
        p.text(R"({"id":1,"result":"ok","data":)" + brackets(32) + "}");
        CHECK(p.failed_with("bad_json"));
        Client h;
        h.text(h.hello_json().substr(0, h.hello_json().size() - 1) + ",\"x\":" + brackets(32) + "}");
        CHECK(h.failed_with("bad_json"));
    }
    {   // stream notices: 32 levels pass, 33 refused
        Client ok(true);
        ok.text(R"({"type":"stream.start","x":)" + brackets(31) + "}");
        CHECK(ok.ev.size() == 1 && ok.ev[0].type == FCC_EV_STREAM_START && !ok.done());
        Client deep(true);
        deep.text(R"({"type":"stream.start","x":)" + brackets(32) + "}");
        CHECK(deep.failed_with("bad_json"));
    }
    {   // a 64 KiB message of brackets, the most a control message can carry, in an object
        Client c;
        c.signed_in_flow(false);
        const std::string r = R"({"id":2,"result":"ok","data":)" + brackets(32000) + "}";
        CHECK(r.size() <= 64 * 1024);
        c.text(r);
        CHECK(c.failed_with("bad_json"));
    }
}

void hostile_sign_in_fields() {
    {   // fields outside the documented two, and structured values, are not passed on
        Client c;
        c.signed_in_flow(false);
        c.text(R"({"id":1,"result":"ok","data":{"session_gen":3,"core_id":"c","extra":[1,2],"nested":{"a":{"b":1}},"note":"n"}})");
        CHECK(c.ev.size() == 1 && c.ev[0].type == FCC_EV_AUTHED && c.ev[0].json == R"({"core_id":"c","session_gen":3})");
    }
    {
        Client c;
        c.signed_in_flow(false);
        c.text(R"({"id":1,"result":"ok","data":{"session_gen":[3],"core_id":{"x":1}}})");
        CHECK(c.ev.size() == 1 && c.ev[0].type == FCC_EV_AUTHED && c.ev[0].json == "{}");
    }
    for (const char* data : {"5", "\"x\"", "[1,2]", "null"}) {   // a data that is not an object
        Client c;
        c.signed_in_flow(false);
        c.text(std::string(R"({"id":1,"result":"ok","data":)") + data + "}");
        CHECK(c.ev.size() == 1 && c.ev[0].type == FCC_EV_AUTHED && c.ev[0].json == "{}" && !c.done());
    }
}

// ------------------------------------------------------------------------------------------------------- contract ---

// The first masked text frame the client wrote (requests are short; 16-bit lengths are enough here).
std::string client_text(const std::string& raw) {
    if (raw.size() < 6) return {};
    size_t len = uint8_t(raw[1]) & 0x7F, i = 2;
    if (len == 126) { len = size_t(uint8_t(raw[2])) << 8 | uint8_t(raw[3]); i = 4; }
    if (raw.size() < i + 4 + len) return {};
    const std::string mask = raw.substr(i, 4);
    std::string p = raw.substr(i + 4, len);
    for (size_t k = 0; k < p.size(); ++k) p[k] = char(p[k] ^ mask[k & 3]);
    return p;
}

// The test exporter is 32 x 0x07 (Client); the approval tests use these nonces.
const std::string kExporter(32, '\x07');
const uint8_t* test_nonce() { static uint8_t n[32]; std::memset(n, 0x11, 32); return n; }
const uint8_t* core_nonce() { static uint8_t n[32]; std::memset(n, 0x22, 32); return n; }
const char* kRequestId = "fk2gkm41wed9h22qsf6fg959qd";
const char* kAllFeatures = R"(["admin.1","events.1","claim.1","pair.approve.1","discovery.1","status_page.1"])";

// A v1.1 hello with these features (a JSON array).
void hello_v11(Client& c, const std::string& features = kAllFeatures) {
    std::string h = c.hello_json();
    h.pop_back();
    c.text(h + ",\"features\":" + features + ",\"claimed\":true}");
}

// Records the message it is asked to sign and answers a fixed DER.
struct SignRec { std::string msg; int calls = 0; bool fail = false; };
const std::string kSigDer = std::string("\x30\x06\x02\x01\x01\x02\x01\x01", 8);
int rec_sign(void* ctx, const uint8_t* msg, size_t n, uint8_t* der, size_t* der_len) {
    auto* r = static_cast<SignRec*>(ctx);
    r->msg.assign(reinterpret_cast<const char*>(msg), n);
    ++r->calls;
    if (r->fail || *der_len < kSigDer.size()) return -1;
    std::memcpy(der, kSigDer.data(), kSigDer.size());
    *der_len = kSigDer.size();
    return 0;
}

std::string b64(const std::string& s) { return fcc::base64url(reinterpret_cast<const uint8_t*>(s.data()), s.size()); }
std::string b64(const uint8_t* p, size_t n) { return fcc::base64url(p, n); }
std::string test_spki() { uint8_t spki[91]; fcc_spki_from_p256(test_point(), spki); return std::string(reinterpret_cast<char*>(spki), 91); }

// The SAS and sas_key of the test approval, from the public helper (itself checked against the golden vectors).
std::string approval_sas(const std::string& core, uint8_t key[32]) {
    char out[7];
    const std::string spki = test_spki();
    CHECK(fcc_pair_sas(reinterpret_cast<const uint8_t*>(kExporter.data()), core.c_str(), reinterpret_cast<const uint8_t*>(spki.data()),
                       test_nonce(), core_nonce(), key, out) == FCC_OK);
    return out;
}
std::string approval_proof(const std::string& core, const std::string& device_id, const char* label = "fidenne-pair-s2") {
    uint8_t key[32];
    approval_sas(core, key);
    const std::string m = label + kExporter + core + device_id;
    const auto h = fcc::hmac_sha256(key, 32, reinterpret_cast<const uint8_t*>(m.data()), m.size());
    return fcc::base64url(h.data(), h.size());
}

void contract_stream_end() {
    {   // completion counts every binary byte, fragments included
        Client c(true);
        c.text(R"({"type":"stream.start"})");
        std::string f;
        put_frame(f, 0x02, "ab");
        put_frame(f, 0x80, "cd");
        c.feed(f);
        c.binary("ef");
        c.text(R"({"type":"stream.end","bytes":6,"reason":"complete"})");
        CHECK(c.ev.size() == 4 && c.ev[1].data == "abcd" && c.ev[3].type == FCC_EV_STREAM_END && c.done() && c.last == FCC_OK);
    }
    for (const char* end : {R"({"type":"stream.end","bytes":5,"reason":"complete"})", R"({"type":"stream.end","reason":"complete"})",
                            R"({"type":"stream.end","bytes":4.0,"reason":"complete"})", R"({"type":"stream.end","bytes":-4,"reason":"complete"})",
                            R"({"type":"stream.end","bytes":"4","reason":"complete"})", R"({"type":"stream.end","bytes":4})",
                            R"({"type":"stream.end","bytes":4,"reason":7})"}) {
        Client c(true);
        c.text(R"({"type":"stream.start"})");
        c.binary("abcd");
        c.text(end);
        CHECK(c.failed_with("bad_stream_end"));
    }
    {   // "complete" before any stream.start is never a success
        Client c(true);
        c.text(R"({"type":"stream.end","bytes":0,"reason":"complete"})");
        CHECK(c.failed_with("bad_stream_end"));
    }
    {   // a ticket refusal ends the stream before start, with its reason kept for the caller
        Client c(true);
        const std::string end = R"({"type":"stream.end","bytes":0,"reason":"ticket_expired"})";
        c.text(end);
        CHECK(c.ev.size() == 1 && c.ev[0].type == FCC_EV_STREAM_END && c.ev[0].json == end && c.done());
    }
    {   // cancelled after data: an end, not a failure of the session (the runtime tells the two apart)
        Client c(true);
        c.text(R"({"type":"stream.start"})");
        c.binary("ab");
        c.text(R"({"type":"stream.end","bytes":2,"reason":"cancelled"})");
        CHECK(c.ev.size() == 3 && c.ev[2].type == FCC_EV_STREAM_END && c.done());
    }
    {
        Client c(true);
        c.text(R"({"type":"stream.start"})");
        CHECK(c.text(R"({"type":"stream.start"})") == FCC_ERR_PROTOCOL && c.failed_with("duplicate_stream_start"));
        Client d(true);
        CHECK(d.binary("x") == FCC_ERR_PROTOCOL && d.failed_with("missing_stream_start"));
    }
    {   // §3.2: an empty reason, and a reason that is missing altogether, are bad_stream_end
        // (not only for "complete": the reason check comes first).
        for (const char* end : {R"({"type":"stream.end","bytes":4,"reason":""})", R"({"type":"stream.end","bytes":4})"}) {
            Client c(true);
            c.text(R"({"type":"stream.start"})");
            c.binary("abcd");
            c.text(end);
            CHECK(c.failed_with("bad_stream_end"));
        }
        // "complete" before any stream.start fails even when bytes would match the (absent) data count.
        Client c(true);
        c.text(R"({"type":"stream.end","bytes":1,"reason":"complete"})");
        CHECK(c.failed_with("bad_stream_end"));
    }
    {   // §3.2: non-complete reasons need no start and no byte count: a ticket refusal, an I/O error,
        // an unknown reason, and a cancellation whose bytes do not match are all delivered as FCC_EV_STREAM_END
        // (the runtime maps them to stream_failed / stream_cancelled, never to a session failure).
        Client before(true);
        before.text(R"({"type":"stream.end","bytes":0,"reason":"io_error"})");
        CHECK(before.ev.size() == 1 && before.ev[0].type == FCC_EV_STREAM_END && before.done());
        Client unknown(true);
        unknown.text(R"({"type":"stream.start"})");
        unknown.binary("ab");
        unknown.text(R"({"type":"stream.end","reason":"mystery"})");
        CHECK(unknown.ev.size() == 3 && unknown.ev[2].type == FCC_EV_STREAM_END && unknown.done());
        Client cancelled(true);
        cancelled.text(R"({"type":"stream.start"})");
        cancelled.binary("ab");
        cancelled.text(R"({"type":"stream.end","bytes":99,"reason":"cancelled"})");
        CHECK(cancelled.ev.size() == 3 && cancelled.ev[2].type == FCC_EV_STREAM_END && cancelled.done());
    }
}

// Every masked text frame the client wrote, unmasked.
std::vector<std::string> client_texts(const std::string& raw) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i + 6 <= raw.size()) {
        size_t len = uint8_t(raw[i + 1]) & 0x7F, h = 2;
        if (len == 126) { len = size_t(uint8_t(raw[i + 2])) << 8 | uint8_t(raw[i + 3]); h = 4; }
        if (raw.size() < i + h + 4 + len) break;
        const std::string mask = raw.substr(i + h, 4);
        std::string p = raw.substr(i + h + 4, len);
        for (size_t k = 0; k < p.size(); ++k) p[k] = char(p[k] ^ mask[k & 3]);
        if ((uint8_t(raw[i]) & 0x0F) == 0x1) out.push_back(p);
        i += h + 4 + len;
    }
    return out;
}

// JSON accessors that never abort (the vendored json is built JSON_NOEXCEPTION here as in the library).
std::string S(const json& j, const char* k) {
    if (!j.is_object()) return {};
    auto it = j.find(k);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}
const json& O(const json& j, const char* k) {
    static const json kNull;
    if (!j.is_object()) return kNull;
    auto it = j.find(k);
    return it != j.end() ? *it : kNull;
}
int64_t I(const json& j, const char* k) {
    const json& v = O(j, k);
    return v.is_number_integer() ? v.get<int64_t>() : -1;
}
std::string code_of(const std::string& reply) { return S(json::parse(reply, nullptr, false), "code"); }

void contract_events() {
    const std::string scan = R"({"type":"event","topic":"scan","seq":1,"lost":0,"data":{"root_id":null,"phase":"walk","files_seen":10,"files_done":2,"errors":0,"percent":null}})";
    const std::string devices = R"({"type":"event","topic":"devices","seq":2,"lost":0,"data":{"change":"online","device_id":"mgv4j81g0p579gqhwpm80zhfsx"}})";
    auto subscribed = [](Client& c, const char* topics) {
        hello_v11(c);
        CHECK(fcc_control_auth(c.s, "dev", "tok", &test_sign, nullptr) == FCC_OK);
        c.text(R"({"id":1,"result":"ok","data":{"session_gen":1,"core_id":")" + c.core_id() + R"(","role":"listener"}})");
        int64_t id = 0;
        CHECK(fcc_control_request(c.s, "events.subscribe", (std::string(R"({"topics":)") + topics + "}").c_str(), &id) == FCC_OK && id == 2);
        c.take_output();
        c.text(std::string(R"({"id":2,"result":"ok","data":{"topics":)") + topics + "}}");
        c.ev.clear();
    };
    {   // never subscribed: dropped silently, the session goes on
        Client c;
        c.signed_in_flow(false);
        CHECK(c.text(scan) == FCC_OK && c.ev.empty() && !c.done());
        c.text(R"({"id":2,"result":"ok","data":{}})");
        CHECK(c.ev.size() == 1 && c.ev[0].type == FCC_EV_REPLY && c.ev[0].id == 2);
    }
    {   // never subscribed: even a topic-less or non-string-topic frame is dropped (L1)
        Client c;
        c.signed_in_flow(false);
        CHECK(c.text(R"({"type":"event","data":{}})") == FCC_OK && c.text(R"({"type":"event","topic":7})") == FCC_OK && c.ev.empty() && !c.done());
    }
    {   // enum values are open (§6): unknown pairing.change / scan.phase / devices.change / dropped reason / peer_class
        // values are dropped and counted, the session stays, and the next known push is delivered
        Client c;
        subscribed(c, R"(["scan","devices","pairing"])");
        CHECK(fcc_session_events_ignored(c.s) == 0 && fcc_session_events_ignored(nullptr) == 0);
        const char* unknown[] = {
            R"({"type":"event","topic":"pairing","seq":1,"lost":0,"data":{"change":"window_extended"}})",
            R"({"type":"event","topic":"scan","seq":2,"lost":0,"data":{"root_id":null,"phase":"paused","files_seen":1,"files_done":0,"errors":0,"percent":null}})",
            R"({"type":"event","topic":"devices","seq":3,"lost":0,"data":{"change":"moved","device_id":"mgv4j81g0p579gqhwpm80zhfsx"}})",
            R"({"type":"event","topic":"pairing","seq":4,"lost":0,"data":{"change":"dropped","request_id":"3456k30c8tk66vh1fgg94088rx","reason":"bored"}})",
            R"({"type":"event","topic":"pairing","seq":5,"lost":0,"data":{"change":"requested","request_id":"fk2gkm41wed9h22qsf6fg959qd","name":"x","platform":"ios","sas":"000001","peer_class":"satellite","expires_in_sec":120}})",
            R"({"type":"event","topic":"scan","seq":6,"lost":0,"data":{"root_id":null,"phase":7,"files_seen":1,"files_done":0,"errors":0,"percent":null}})"};
        for (const char* u : unknown) CHECK(c.text(u) == FCC_OK && c.ev.empty() && !c.done());
        CHECK(fcc_session_events_ignored(c.s) == 6);
        // seq still counts: an ignored push moves it on, so its seq cannot be replayed
        c.text(R"({"type":"event","topic":"pairing","seq":6,"lost":0,"data":{"change":"window_opened"}})");
        CHECK(c.failed_with("bad_event"));
        Client d;
        subscribed(d, R"(["pairing"])");
        d.text(unknown[0]);
        d.text(R"({"type":"event","topic":"pairing","seq":2,"lost":0,"data":{"change":"window_opened"}})");
        CHECK(d.ev.size() == 1 && d.ev[0].type == FCC_EV_EVENT && fcc_session_events_ignored(d.s) == 1 && !d.done());
        // a known value with its keys missing is a broken frame, not an open value
        d.text(R"({"type":"event","topic":"pairing","seq":3,"lost":0,"data":{"change":"dropped","request_id":"3456k30c8tk66vh1fgg94088rx"}})");
        CHECK(d.failed_with("bad_event"));
    }
    {   // confirmed topics this build does not know are not kept (L2): their pushes are dropped
        Client c;
        subscribed(c, R"(["scan","weather"])");
        c.text(R"({"type":"event","topic":"weather","seq":1,"lost":0,"data":{}})");
        CHECK(c.ev.empty() && !c.done() && fcc_session_events_ignored(c.s) == 0);
    }
    {   // the auth reply's role is kept (§8.4)
        Client c;
        hello_v11(c);
        fcc_control_auth(c.s, "dev", "tok", &test_sign, nullptr);
        c.ev.clear();
        c.text(R"({"id":1,"result":"ok","data":{"session_gen":1,"core_id":")" + c.core_id() + R"(","role":"admin"}})");
        CHECK(c.ev.size() == 1 && c.ev[0].type == FCC_EV_AUTHED && c.ev[0].json == "{\"core_id\":\"" + c.core_id() + "\",\"role\":\"admin\",\"session_gen\":1}");
    }
    {   // subscribed: the Core's reply sets the topics; pushes of those are delivered whole, request id 0; others dropped
        Client c;
        hello_v11(c);
        int64_t id = 0;
        CHECK(fcc_control_request(c.s, "events.subscribe", R"({"topics":["scan","health"]})", &id) == FCC_OK);
        const auto req = client_texts(c.take_output());
        CHECK(!req.empty() && req.back().find("\"cmd\":\"events.subscribe\"") != std::string::npos);
        c.ev.clear();
        c.text(scan);   // before the reply: not confirmed yet
        CHECK(c.ev.empty() && !c.done());
        c.text("{\"id\":" + std::to_string(id) + R"(,"result":"ok","data":{"topics":["scan","health"]}})");
        CHECK(c.ev.size() == 1 && c.ev[0].type == FCC_EV_REPLY);
        c.text(scan);
        CHECK(c.ev.size() == 2 && c.ev[1].type == FCC_EV_EVENT && c.ev[1].id == 0 && c.ev[1].json == scan && !c.done());
        c.text(devices);   // not subscribed (admin topic)
        CHECK(c.ev.size() == 2 && !c.done());
        // between a reply and its binary frame
        int64_t art = 0;
        fcc_control_request(c.s, "library.artwork", "{}", &art);
        c.text("{\"id\":" + std::to_string(art) + R"(,"result":"ok","data":{"binary_follows":true}})");
        std::string s3 = scan;
        s3.replace(s3.find("\"seq\":1"), 7, "\"seq\":3");
        c.text(s3);
        c.binary("IMG");
        CHECK(c.ev.size() == 4 && c.ev[2].type == FCC_EV_EVENT && c.ev[3].type == FCC_EV_REPLY && c.ev[3].id == art && c.ev[3].data == "IMG");
        // unsubscribe all: later pushes dropped
        int64_t un = 0;
        CHECK(fcc_control_request(c.s, "events.unsubscribe", "{}", &un) == FCC_OK);
        c.text("{\"id\":" + std::to_string(un) + R"(,"result":"ok","data":{"topics":[]}})");
        std::string s4 = scan;
        s4.replace(s4.find("\"seq\":1"), 7, "\"seq\":4");
        c.text(s4);
        CHECK(c.ev.size() == 5 && c.ev[4].type == FCC_EV_REPLY && !c.done());
    }
    {   // a subscribed push whose frame breaks §6: missing seq, data not an object, missing keys, missing lost, negative lost,
        // seq not an integer, no topic
        for (const char* bad : {R"({"type":"event","topic":"scan","lost":0,"data":{}})",
                                R"({"type":"event","topic":"scan","seq":1,"lost":0,"data":[]})",
                                R"({"type":"event","topic":"scan","seq":1,"lost":0,"data":{"root_id":null,"phase":"walk","files_seen":0}})",
                                R"({"type":"event","topic":"scan","seq":1,"data":{"root_id":null,"phase":"walk","files_seen":0,"files_done":0,"errors":0,"percent":null}})",
                                R"({"type":"event","topic":"scan","seq":1,"lost":-1,"data":{"root_id":null,"phase":"walk","files_seen":0,"files_done":0,"errors":0,"percent":null}})",
                                R"({"type":"event","topic":"scan","seq":1.5,"lost":0,"data":{"root_id":null,"phase":"walk","files_seen":0,"files_done":0,"errors":0,"percent":null}})",
                                R"({"type":"event","data":{}})"}) {
            Client c;
            subscribed(c, R"(["scan"])");
            c.text(bad);
            CHECK(c.failed_with("bad_event"));
        }
        Client c;
        subscribed(c, R"(["scan"])");
        c.text(scan);
        c.text(scan);   // the same seq again
        CHECK(c.ev.size() == 2 && c.ev[0].type == FCC_EV_EVENT && c.failed_with("bad_event"));
        Client d;
        subscribed(d, R"(["scan"])");
        d.text(R"({"type":"event","topic":"scan","seq":1,"lost":0,"data":)" + brackets(32) + "}");
        CHECK(d.failed_with("bad_json"));
    }
    {   // a subscribe reply without the topic list
        for (const char* r : {R"({"id":1,"result":"ok","data":{}})", R"({"id":1,"result":"ok","data":{"topics":"scan"}})",
                              R"({"id":1,"result":"ok","data":{"topics":[1]}})", R"({"id":1,"result":"ok"})"}) {
            Client c;
            hello_v11(c);
            int64_t id = 0;
            fcc_control_request(c.s, "events.subscribe", R"({"topics":["scan"]})", &id);
            c.text(r);
            CHECK(c.failed_with("bad_topics"));
        }
        Client c;   // refused (forbidden): nothing subscribed, the reply delivered
        hello_v11(c);
        int64_t id = 0;
        fcc_control_request(c.s, "events.subscribe", R"({"topics":["pairing"]})", &id);
        c.ev.clear();
        c.text(R"({"id":1,"result":"refused","code":"forbidden"})");
        c.text(R"({"type":"event","topic":"pairing","seq":1,"lost":0,"data":{"change":"window_opened"}})");
        CHECK(c.ev.size() == 1 && c.ev[0].type == FCC_EV_REPLY && code_of(c.ev[0].json) == "forbidden" && !c.done());
    }
    {   // "type":"event" with an id is a reply, not a push
        Client c;
        c.signed_in_flow(false);
        const std::string r = R"({"id":2,"type":"event","result":"ok"})";
        c.text(r);
        CHECK(c.ev.size() == 1 && c.ev[0].type == FCC_EV_REPLY && c.ev[0].id == 2 && c.ev[0].json == r);
    }
    {   // feature gating (§8.4): a v1 Core gets no events.*, admin.* or device.forget
        Client c;
        c.hello();
        int64_t id = 0;
        CHECK(fcc_control_request(c.s, "events.subscribe", R"({"topics":["scan"]})", &id) == FCC_ERR_UNSUPPORTED);
        CHECK(fcc_control_request(c.s, "events.unsubscribe", "{}", &id) == FCC_ERR_UNSUPPORTED);
        CHECK(fcc_control_request(c.s, "admin.status", "{}", &id) == FCC_ERR_UNSUPPORTED);
        CHECK(fcc_control_request(c.s, "device.forget", "{}", &id) == FCC_ERR_UNSUPPORTED);
        CHECK(c.take_output().empty());
        CHECK(fcc_control_request(c.s, "library.browse", "{}", &id) == FCC_OK);
        Client e;   // events.1 only
        hello_v11(e, R"(["events.1"])");
        CHECK(fcc_control_request(e.s, "events.subscribe", R"({"topics":["scan"]})", &id) == FCC_OK);
        CHECK(fcc_control_request(e.s, "device.forget", "{}", &id) == FCC_ERR_UNSUPPORTED);
        Client a;   // admin.1: device.forget goes out; ok, then the Core closes the connection (§5.1)
        hello_v11(a, R"(["admin.1"])");
        CHECK(fcc_control_request(a.s, "device.forget", "{}", &id) == FCC_OK);
        a.ev.clear();
        a.text("{\"id\":" + std::to_string(id) + R"(,"result":"ok","data":{}})");
        std::string close;
        put_frame(close, 0x88, std::string("\x03\xe8", 2));
        a.feed(close);
        CHECK(a.ev.size() == 2 && a.ev[0].type == FCC_EV_REPLY && a.ev[1].type == FCC_EV_CLOSED && a.done());
    }
}

// The approval flow up to the point named: 0 = request sent, 1 = reveal sent, 2 = pending (SAS shown).
struct Approval {
    Client c;
    SignRec sig;
    std::vector<std::string> sent;
    explicit Approval(int upto, const char* name = "Living room", const char* platform = "windows") {
        hello_v11(c);
        c.take_output();
        c.ev.clear();
        CHECK(fcc_control_pair_request(c.s, test_point(), test_nonce(), name, platform, &rec_sign, &sig) == FCC_OK);
        sent = client_texts(c.take_output());
        if (upto >= 1) accept();
        if (upto >= 2) c.text(R"({"id":2,"result":"accepted","data":{"state":"pending"}})");
    }
    void accept(const std::string& data = "") {
        c.text(R"({"id":1,"result":"accepted","data":)" +
               (data.empty() ? R"({"request_id":")" + std::string(kRequestId) + R"(","core_nonce":")" + b64(core_nonce(), 32) + R"(","expires_in_sec":120})" : data) +
               "}");
        for (auto& t : client_texts(c.take_output())) sent.push_back(t);
    }
    void final_ok(const std::string& proof, const std::string& device_id = "0dgtfzpvec85wvmz5jrd5b4xvr", const std::string& core = "") {
        c.text(R"({"id":2,"result":"ok","data":{"device_id":")" + device_id + R"(","token":"tok","core_id":")" + (core.empty() ? c.core_id() : core) +
               R"(","server_proof":")" + proof + R"(","role":"listener"}})");
    }
};

void contract_pair_request() {
    {   // the whole flow: commit, reveal on accept, the SAS on the interim reply, the approval
        Approval a(0);
        const std::string core = a.c.core_id();
        CHECK(a.sent.size() == 1);
        const json rq = json::parse(a.sent.empty() ? "" : a.sent[0], nullptr, false);
        const json& args = O(rq, "args");
        uint8_t commit[32];
        fcc_pair_commit(test_nonce(), commit);
        CHECK(S(rq, "cmd") == "pair.request" && I(rq, "id") == 1 && args.is_object() && args.size() == 4);
        CHECK(S(args, "device_pub") == b64(test_spki()) && S(args, "commit") == b64(commit, 32) && S(args, "name") == "Living room" &&
              S(args, "platform") == "windows");
        // nothing secret on the wire yet: the nonce is only committed
        CHECK(a.sent[0].find(b64(test_nonce(), 32)) == std::string::npos);
        // the reveal signature was made at once, over "fidenne-pair-r1" || exporter || core_id || device_nonce
        CHECK(a.sig.calls == 1 && a.sig.msg == "fidenne-pair-r1" + kExporter + core + std::string(reinterpret_cast<const char*>(test_nonce()), 32));
        a.accept();
        CHECK(a.c.ev.empty() && !a.c.done() && a.sent.size() == 2);
        const json rv = json::parse(a.sent.size() > 1 ? a.sent[1] : "", nullptr, false);
        const json& ra = O(rv, "args");
        CHECK(S(rv, "cmd") == "pair.reveal" && I(rv, "id") == 2 && ra.is_object() && ra.size() == 3);
        CHECK(S(ra, "request_id") == kRequestId && S(ra, "device_nonce") == b64(test_nonce(), 32) && S(ra, "sig") == b64(kSigDer));
        // one pairing at a time, and nothing else while it is open (the Core would answer busy)
        int64_t id = 0;
        SignRec other;
        CHECK(fcc_control_pair(a.c.s, kPairCode, test_point()) == FCC_ERR_STATE);
        CHECK(fcc_control_pair_request(a.c.s, test_point(), test_nonce(), "x", "ios", &rec_sign, &other) == FCC_ERR_STATE && other.calls == 0);
        CHECK(fcc_control_auth(a.c.s, "dev", "tok", &test_sign, nullptr) == FCC_ERR_STATE);
        CHECK(fcc_control_request(a.c.s, "library.browse", "{}", &id) == FCC_ERR_STATE);
        a.c.text(R"({"id":2,"result":"accepted","data":{"state":"pending"}})");
        uint8_t key[32];
        const std::string sas = approval_sas(core, key);
        CHECK(a.c.ev.size() == 1 && a.c.ev[0].type == FCC_EV_PAIR_PENDING &&
              a.c.ev[0].json == R"({"expires_in_sec":120,"request_id":")" + std::string(kRequestId) + R"(","sas":")" + sas + "\"}" && !a.c.done());
        a.final_ok(approval_proof(core, "0dgtfzpvec85wvmz5jrd5b4xvr"));
        CHECK(a.c.ev.size() == 2 && a.c.ev[1].type == FCC_EV_PAIRED &&
              a.c.ev[1].json == "{\"core_id\":\"" + core + "\",\"device_id\":\"0dgtfzpvec85wvmz5jrd5b4xvr\",\"role\":\"listener\",\"token\":\"tok\"}" &&
              !a.c.done());
        // paired: other commands go out again
        CHECK(fcc_control_auth(a.c.s, "0dgtfzpvec85wvmz5jrd5b4xvr", "tok", &test_sign, nullptr) == FCC_OK);
    }
    {   // refusals of pair.request (words.json) and of pair.reveal, before and after the interim reply: the whole reply, and
        // the device may ask again
        for (const char* code : {"not_lan", "not_claimed", "busy", "rate_limited", "bad_request", "unknown_command"}) {
            Approval a(0);
            const std::string r = std::string(R"({"id":1,"result":"refused","code":")") + code + "\"}";
            a.c.text(r);
            CHECK(a.c.ev.size() == 1 && a.c.ev[0].type == FCC_EV_REPLY && a.c.ev[0].id == 1 && a.c.ev[0].json == r && !a.c.done());
            SignRec again;
            // a nonce once committed is never used again (L5), and an all-zero one never: the retry takes a fresh one
            CHECK(fcc_control_pair_request(a.c.s, test_point(), test_nonce(), "Living room", "windows", &rec_sign, &again) == FCC_ERR_ARG);
            static const uint8_t zero[32] = {0};
            CHECK(fcc_control_pair_request(a.c.s, test_point(), zero, "Living room", "windows", &rec_sign, &again) == FCC_ERR_ARG);
            CHECK(again.calls == 0 && a.c.take_output().empty());
            CHECK(fcc_control_pair_request(a.c.s, test_point(), core_nonce(), "Living room", "windows", &rec_sign, &again) == FCC_OK);
        }
        for (int stage = 1; stage <= 2; ++stage)
            for (const char* code : {"unauthenticated", "not_found", "busy", "denied", "expired", "bad_request"}) {
                Approval a(stage);
                a.c.ev.clear();
                const std::string r = std::string(R"({"id":2,"result":"refused","code":")") + code + "\"}";
                a.c.text(r);
                CHECK(a.c.ev.size() == 1 && a.c.ev[0].type == FCC_EV_REPLY && a.c.ev[0].id == 2 && a.c.ev[0].json == r && !a.c.done());
                int64_t id = 0;
                CHECK(fcc_control_request(a.c.s, "library.browse", "{}", &id) == FCC_OK);
            }
    }
    {   // a broken accept: request_id not id26, core_nonce not 32 bytes, expires missing or not positive, data missing, "ok"
        const std::string cn = b64(core_nonce(), 32);
        for (const std::string& data : {R"({"request_id":"r-1","core_nonce":")" + cn + R"(","expires_in_sec":120})",
                                        R"({"request_id":")" + std::string(kRequestId) + R"(","core_nonce":")" + b64(core_nonce(), 31) + R"(","expires_in_sec":120})",
                                        R"({"request_id":")" + std::string(kRequestId) + R"(","core_nonce":")" + cn + R"("})",
                                        R"({"request_id":")" + std::string(kRequestId) + R"(","core_nonce":")" + cn + R"(","expires_in_sec":0})",
                                        R"({"request_id":")" + std::string(kRequestId) + R"(","core_nonce":")" + cn + R"(","expires_in_sec":"120"})",
                                        R"({"request_id":")" + std::string(kRequestId) + R"(","core_nonce":")" + cn + R"(","expires_in_sec":601})",
                                        R"({"request_id":")" + std::string(kRequestId) + R"(","core_nonce":")" + cn + R"(","expires_in_sec":9223372036854775807})",
                                        std::string("[1]")}) {
            Approval a(0);
            a.accept(data);
            CHECK(a.c.failed_with("bad_pair_request") && a.sent.size() == 1);
        }
        Approval a(0);
        a.c.text(R"({"id":1,"result":"ok","data":{}})");
        CHECK(a.c.failed_with("bad_pair_request"));
        Approval p(0);   // "pending" is not a v1.1 result
        p.c.text(R"({"id":1,"result":"pending","data":{"request_id":"r","sas":"000000"}})");
        CHECK(p.c.failed_with("bad_pair_request"));
    }
    {   // a broken reveal answer: ok before the interim reply, the interim reply twice, an interim reply of another state
        Approval a(1);
        a.final_ok(approval_proof(a.c.core_id(), "0dgtfzpvec85wvmz5jrd5b4xvr"));
        CHECK(a.c.failed_with("bad_pair_reveal"));
        Approval b(2);
        b.c.text(R"({"id":2,"result":"accepted","data":{"state":"pending"}})");
        CHECK(b.c.failed_with("bad_pair_reveal"));
        Approval d(1);
        d.c.text(R"({"id":2,"result":"accepted","data":{"state":"approved"}})");
        CHECK(d.c.failed_with("bad_pair_reveal"));
    }
    {   // a wrong server_proof: the v1 label, another device, another Core, keyed without the core_nonce; no device_id or token
        const std::string core = Client().core_id();
        for (int v = 0; v < 5; ++v) {
            Approval a(2);
            if (v == 0) a.final_ok(approval_proof(core, "0dgtfzpvec85wvmz5jrd5b4xvr", "fidenne-pair-s1"));
            if (v == 1) a.final_ok(approval_proof(core, "wbgeqvsjkb4cxyxqm1gv8gfnj0"));
            if (v == 2) a.final_ok(approval_proof(core, "0dgtfzpvec85wvmz5jrd5b4xvr"), "0dgtfzpvec85wvmz5jrd5b4xvr", std::string(64, 'a'));
            if (v == 3) {
                // the provisional exporter-only key (no nonces) that contract v1.1 rejected
                const std::string t = "fidenne-sas-v1" + kExporter + core + test_spki();
                const auto k = fcc::sha256(reinterpret_cast<const uint8_t*>(t.data()), t.size());
                const std::string m = "fidenne-pair-s2" + kExporter + core + "0dgtfzpvec85wvmz5jrd5b4xvr";
                const auto h = fcc::hmac_sha256(k.data(), 32, reinterpret_cast<const uint8_t*>(m.data()), m.size());
                a.final_ok(fcc::base64url(h.data(), 32));
            }
            if (v == 4) a.final_ok(approval_proof(core, ""), "");
            CHECK(a.c.failed_with("server_proof_invalid"));
        }
    }
    {   // arguments and state
        Client c;
        hello_v11(c);
        int64_t id = 0;
        SignRec r;
        CHECK(fcc_control_request(c.s, "pair.request", "{}", &id) == FCC_ERR_ARG);
        CHECK(fcc_control_request(c.s, "pair.reveal", "{}", &id) == FCC_ERR_ARG);
        for (const std::string& bad : {std::string(), std::string(65, 'n'), std::string("Galaxy\x01S26"), std::string("Galaxy\xc2\x85S26"),
                                       std::string("Galaxy\xe2\x80\x8bS26"), std::string("a\xe2\x80\xae" "b"), std::string("caf\xe9"),
                                       std::string("\xc0\xaf"), std::string("\xed\xa0\x80")})
            CHECK(fcc_control_pair_request(c.s, test_point(), test_nonce(), bad.c_str(), "windows", &rec_sign, &r) == FCC_ERR_ARG);
        CHECK(fcc_control_pair_request(c.s, test_point(), test_nonce(), std::string(64, 'n').c_str(), "beos", &rec_sign, &r) == FCC_ERR_ARG);
        CHECK(fcc_control_pair_request(c.s, test_point(), test_nonce(), "n", nullptr, &rec_sign, &r) == FCC_ERR_ARG);
        CHECK(fcc_control_pair_request(c.s, test_point(), test_nonce(), nullptr, "ios", &rec_sign, &r) == FCC_ERR_ARG);
        CHECK(fcc_control_pair_request(c.s, test_point(), nullptr, "n", "ios", &rec_sign, &r) == FCC_ERR_ARG);
        CHECK(fcc_control_pair_request(c.s, test_point(), test_nonce(), "n", "ios", nullptr, &r) == FCC_ERR_ARG);
        CHECK(fcc_control_pair_request(nullptr, test_point(), test_nonce(), "n", "ios", &rec_sign, &r) == FCC_ERR_ARG);
        uint8_t badpt[65];
        std::memcpy(badpt, test_point(), 65);
        badpt[0] = 2;
        CHECK(fcc_control_pair_request(c.s, badpt, test_nonce(), "n", "ios", &rec_sign, &r) == FCC_ERR_ARG);
        CHECK(r.calls == 0 && c.take_output().empty());
        r.fail = true;   // the signer fails: nothing is sent
        CHECK(fcc_control_pair_request(c.s, test_point(), test_nonce(), "n", "ios", &rec_sign, &r) == FCC_ERR_ARG && c.take_output().empty());
        r.fail = false;
        CHECK(fcc_control_pair_request(c.s, test_point(), test_nonce(), std::string(64, 'n').c_str(), "ipados", &rec_sign, &r) == FCC_OK);
        Client k;   // 64 code points of Korean (192 bytes) is a valid name
        hello_v11(k);
        std::string ko;
        for (int i = 0; i < 64; ++i) ko += "\xea\xb0\x80";
        CHECK(fcc_control_pair_request(k.s, test_point(), test_nonce(), ko.c_str(), "android", &rec_sign, &r) == FCC_OK);
        Client early;   // before hello
        CHECK(fcc_control_pair_request(early.s, test_point(), test_nonce(), "n", "ios", &rec_sign, &r) == FCC_ERR_STATE);
        Client v1;   // a v1 Core (no features), and a v1.1 Core without pair.approve.1: use a code
        v1.hello();
        CHECK(fcc_control_pair_request(v1.s, test_point(), test_nonce(), "n", "ios", &rec_sign, &r) == FCC_ERR_UNSUPPORTED);
        Client nf;
        hello_v11(nf, R"(["admin.1","events.1","claim.1"])");
        CHECK(fcc_control_pair_request(nf.s, test_point(), test_nonce(), "n", "ios", &rec_sign, &r) == FCC_ERR_UNSUPPORTED);
        Client bf;   // features that are not an array of strings count as none
        hello_v11(bf, R"("pair.approve.1")");
        CHECK(fcc_control_pair_request(bf.s, test_point(), test_nonce(), "n", "ios", &rec_sign, &r) == FCC_ERR_UNSUPPORTED);
        char out[7];
        uint8_t ex[32] = {0};
        const std::string spki = test_spki();
        const auto* sp = reinterpret_cast<const uint8_t*>(spki.data());
        CHECK(fcc_pair_sas(ex, "not-hex", sp, test_nonce(), core_nonce(), nullptr, out) == FCC_ERR_ARG);
        CHECK(fcc_pair_sas(nullptr, c.core_id().c_str(), sp, test_nonce(), core_nonce(), nullptr, out) == FCC_ERR_ARG);
        CHECK(fcc_pair_sas(ex, c.core_id().c_str(), sp, nullptr, core_nonce(), nullptr, out) == FCC_ERR_ARG);
        std::string badspki = spki;
        badspki[0] = 0x31;
        CHECK(fcc_pair_sas(ex, c.core_id().c_str(), reinterpret_cast<const uint8_t*>(badspki.data()), test_nonce(), core_nonce(), nullptr, out) == FCC_ERR_ARG);
        CHECK(fcc_pair_commit(nullptr, ex) == FCC_ERR_ARG && fcc_abi_version() == FCC_ABI_VERSION && FCC_ABI_VERSION == 3u);
    }
    {   // a reply nested past the limit
        Approval a(0);
        a.c.text(R"({"id":1,"result":"accepted","data":{"request_id":"r","x":)" + brackets(31) + "}}");
        CHECK(a.c.failed_with("bad_json"));
    }
    {   // the v1 code pairing keeps the v1.1 role (§8.4)
        Client c;
        c.signed_in_flow(true);
        const std::string core = c.core_id();
        c.text(R"({"id":1,"result":"ok","data":{"device_id":"d1","token":"tok","core_id":")" + core + R"(","server_proof":")" +
               server_proof(core, "d1") + R"(","role":"owner"}})");
        CHECK(c.ev.size() == 1 && c.ev[0].type == FCC_EV_PAIRED &&
              c.ev[0].json == "{\"core_id\":\"" + core + "\",\"device_id\":\"d1\",\"role\":\"owner\",\"token\":\"tok\"}");
    }
}

void contract_app_strings() {
    {   // app strings that are not UTF-8 are replaced (U+FFFD), never a strict dump (an abort under JSON_NOEXCEPTION)
        Client c;
        c.hello();
        c.take_output();
        CHECK(fcc_control_auth(c.s, "dev\xff", "tok\xc3", &test_sign, nullptr) == FCC_OK);
        const std::string req = client_text(c.take_output());
        CHECK(req.find("\"device_id\":\"dev\xef\xbf\xbd\"") != std::string::npos && req.find("\"token\":\"tok\xef\xbf\xbd\"") != std::string::npos);
    }
    {   // a request whose args are not valid UTF-8 JSON is refused before anything is sent
        Client c;
        c.hello();
        c.take_output();
        int64_t id = 0;
        CHECK(fcc_control_request(c.s, "library.search", "{\"q\":\"\xff\"}", &id) == FCC_ERR_ARG && c.take_output().empty());
    }
}

// ----------------------------------------------------------------------------------- pairing UI words (ABI 3) ---
// fcc_control_pair_ex (name and platform, only to a Core that names admin.1), fcc_session_has_feature,
// fcc_reply_retry_after_sec and the hello summary the Windows pairing screens read.

// A hello with this features array (empty string: no "features" key, a v1 Core) and this claimed text (empty: no key).
void hello_with(Client& c, const std::string& features, const std::string& claimed = "") {
    std::string h = c.hello_json();
    h.pop_back();
    if (!features.empty()) h += ",\"features\":" + features;
    if (!claimed.empty()) h += ",\"claimed\":" + claimed;
    c.text(h + "}");
}

std::vector<std::string> str_list(const json& a) {
    std::vector<std::string> v;
    if (a.is_array()) for (const auto& x : a) if (x.is_string()) v.push_back(x.get<std::string>());
    return v;
}

void contract_pairing_ui() {
    const std::string long_name(65, 'a');
    {   // a v1 Core (no features): name and platform are validated, never sent; the pair is the v1 two-key request
        Client c;
        CHECK(fcc_session_has_feature(c.s, "admin.1") == 0);   // before the hello
        hello_with(c, "");
        c.take_output();
        CHECK(fcc_session_has_feature(c.s, "admin.1") == 0 && fcc_session_has_feature(c.s, nullptr) == 0 && fcc_session_has_feature(nullptr, "admin.1") == 0);
        CHECK(fcc_control_pair_ex(c.s, kPairCode, test_point(), "Living room", "windows") == FCC_OK);
        const auto w = client_texts(c.take_output());
        CHECK(w.size() == 1);
        const json rq = json::parse(w.empty() ? "" : w[0], nullptr, false);
        CHECK(S(rq, "cmd") == "pair" && I(rq, "id") == 1 && O(rq, "args").is_object() && O(rq, "args").size() == 2);
        CHECK(!w.empty() && w[0].find("name") == std::string::npos && w[0].find("platform") == std::string::npos && w[0].find("Living") == std::string::npos);
    }
    {   // features that lack admin.1 (any other feature) count as a v1 Core for this purpose
        Client c;
        hello_with(c, R"(["events.1","pair.approve.1"])", "true");
        c.take_output();
        CHECK(fcc_session_has_feature(c.s, "events.1") == 1 && fcc_session_has_feature(c.s, "admin.1") == 0);
        CHECK(fcc_control_pair_ex(c.s, kPairCode, test_point(), "Living room", "windows") == FCC_OK);
        const auto w = client_texts(c.take_output());
        CHECK(w.size() == 1 && O(json::parse(w.empty() ? "" : w[0], nullptr, false), "args").size() == 2);
    }
    {   // admin.1: both keys
        Client c;
        hello_with(c, R"(["admin.1"])", "false");
        c.take_output();
        CHECK(fcc_session_has_feature(c.s, "admin.1") == 1);
        CHECK(fcc_control_pair_ex(c.s, kPairCode, test_point(), "Living room", "windows") == FCC_OK);
        const auto w = client_texts(c.take_output());
        const json args = O(json::parse(w.empty() ? "" : w[0], nullptr, false), "args");
        CHECK(w.size() == 1 && args.size() == 4 && S(args, "name") == "Living room" && S(args, "platform") == "windows" &&
              S(args, "device_pub") == b64(test_spki()) && !S(args, "proof").empty());
    }
    {   // each of the two is optional alone; NULL and "" leave one out; the old fcc_control_pair is the same wire as (NULL, NULL)
        const char* names[] = {"Kitchen", nullptr, "", nullptr, "Kitchen"};
        const char* plats[] = {nullptr, "macos", "", "", ""};
        const size_t sizes[] = {3, 3, 2, 2, 3};
        for (int i = 0; i < 5; ++i) {
            Client c;
            hello_with(c, R"(["admin.1","claim.1"])", "true");
            c.take_output();
            CHECK(fcc_control_pair_ex(c.s, kPairCode, test_point(), names[i], plats[i]) == FCC_OK);
            const auto w = client_texts(c.take_output());
            CHECK(w.size() == 1 && O(json::parse(w.empty() ? "" : w[0], nullptr, false), "args").size() == sizes[i]);
        }
        Client a, b;
        hello_with(a, R"(["admin.1"])");
        hello_with(b, R"(["admin.1"])");
        a.take_output();
        b.take_output();
        CHECK(fcc_control_pair(a.s, kPairCode, test_point()) == FCC_OK && fcc_control_pair_ex(b.s, kPairCode, test_point(), nullptr, nullptr) == FCC_OK);
        const auto wa = client_texts(a.take_output()), wb = client_texts(b.take_output());
        CHECK(wa.size() == 1 && wb.size() == 1 && O(json::parse(wa[0], nullptr, false), "args") == O(json::parse(wb[0], nullptr, false), "args"));
    }
    {   // a bad name or platform is FCC_ERR_ARG on every Core (a v1 Core included), nothing is sent, and the session stays usable
        for (const char* features : {"", R"(["admin.1"])"}) {
            Client c;
            hello_with(c, features);
            c.take_output();
            for (const std::string& bad : {std::string("bad\x01name"), std::string("tab\there"), std::string("\xff\xfe"), long_name,
                                           std::string("zero\xe2\x80\x8b" "width"), std::string("a\xe2\x80\xa8" "b")})
                CHECK(fcc_control_pair_ex(c.s, kPairCode, test_point(), bad.c_str(), "windows") == FCC_ERR_ARG);
            for (const char* bad : {"beos", "Windows", "windows ", "tvos"})
                CHECK(fcc_control_pair_ex(c.s, kPairCode, test_point(), "ok", bad) == FCC_ERR_ARG);
            CHECK(fcc_control_pair_ex(c.s, "0123-4567", test_point(), "ok", "windows") == FCC_ERR_ARG);   // the code is still checked
            CHECK(fcc_control_pair_ex(c.s, kPairCode, nullptr, "ok", "windows") == FCC_ERR_ARG);
            CHECK(c.take_output().empty());
            CHECK(fcc_control_pair_ex(c.s, kPairCode, test_point(), std::string(64, 'a').c_str(), "ipados") == FCC_OK);   // 64 is the limit
            CHECK(client_texts(c.take_output()).size() == 1);
        }
    }
    {   // before the hello: not allowed; one pairing at a time
        Client c;
        CHECK(fcc_control_pair_ex(c.s, kPairCode, test_point(), "n", "windows") == FCC_ERR_STATE);
        hello_with(c, R"(["admin.1"])");
        c.take_output();
        CHECK(fcc_control_pair_ex(c.s, kPairCode, test_point(), "n", "windows") == FCC_OK);
        CHECK(fcc_control_pair_ex(c.s, kPairCode, test_point(), "n", "windows") == FCC_ERR_STATE);
    }
    {   // the pair answer: FCC_EV_PAIRED carries the role the Core sent
        Client c;
        hello_with(c, R"(["admin.1"])", "false");
        c.take_output();
        CHECK(fcc_control_pair_ex(c.s, kPairCode, test_point(), "Living room", "windows") == FCC_OK);
        c.take_output();
        c.ev.clear();
        const std::string core = c.core_id();
        c.text(R"({"id":1,"result":"ok","data":{"device_id":"d1","token":"tok","core_id":")" + core + R"(","server_proof":")" +
               server_proof(core, "d1") + R"(","role":"owner"}})");
        CHECK(c.ev.size() == 1 && c.ev[0].type == FCC_EV_PAIRED && S(json::parse(c.ev[0].json, nullptr, false), "role") == "owner");
    }
    {   // retry_after_sec: the lock doubles 60, 120 (§7.1), the session stays open and the app asks again after the wait
        Client c;
        hello_with(c, R"(["admin.1"])", "true");
        const int64_t want[] = {60, 120};
        for (int i = 0; i < 2; ++i) {
            c.take_output();
            c.ev.clear();
            CHECK(fcc_control_pair_ex(c.s, kPairCode, test_point(), "n", "windows") == FCC_OK);
            c.take_output();
            c.text(R"({"id":)" + std::to_string(i + 1) + R"(,"result":"refused","code":"pairing_locked","data":{"retry_after_sec":)" +
                   std::to_string(want[i]) + "}}");
            CHECK(c.ev.size() == 1 && c.ev[0].type == FCC_EV_REPLY && !c.done());
            CHECK(!c.ev.empty() && fcc_reply_retry_after_sec(c.ev[0].json.c_str()) == want[i]);
        }
    }
    {   // everything else is 0: absent (a v1 Core), another code, another result, out of range, the wrong type, hostile input
        const char* zero[] = {
            R"({"id":1,"result":"refused","code":"pairing_locked"})",
            R"({"id":1,"result":"refused","code":"pairing_locked","data":{}})",
            R"({"id":1,"result":"refused","code":"pairing_locked","data":[60]})",
            R"({"id":1,"result":"refused","code":"pairing_locked","data":"60"})",
            R"({"id":1,"result":"refused","code":"pairing_locked","data":{"retry_after_sec":0}})",
            R"({"id":1,"result":"refused","code":"pairing_locked","data":{"retry_after_sec":-60}})",
            R"({"id":1,"result":"refused","code":"pairing_locked","data":{"retry_after_sec":901}})",
            R"({"id":1,"result":"refused","code":"pairing_locked","data":{"retry_after_sec":18446744073709551615}})",
            R"({"id":1,"result":"refused","code":"pairing_locked","data":{"retry_after_sec":60.5}})",
            R"({"id":1,"result":"refused","code":"pairing_locked","data":{"retry_after_sec":"60"}})",
            R"({"id":1,"result":"refused","code":"pairing_locked","data":{"retry_after_sec":true}})",
            R"({"id":1,"result":"refused","code":"pairing_locked","data":{"retry_after_sec":null}})",
            R"({"id":1,"result":"refused","code":"pairing_closed","data":{"retry_after_sec":60}})",
            R"({"id":1,"result":"refused","code":7,"data":{"retry_after_sec":60}})",
            R"({"id":1,"result":"ok","code":"pairing_locked","data":{"retry_after_sec":60}})",
            R"({"id":1,"code":"pairing_locked","data":{"retry_after_sec":60}})",
            "[]", "null", "7", "\"x\"", "{", "", R"({"result":"refused","code":"pairing_locked","data":{"retry_after_sec":)"};
        for (const char* z : zero) CHECK(fcc_reply_retry_after_sec(z) == 0);
        CHECK(fcc_reply_retry_after_sec(nullptr) == 0);
        const std::string deep = R"({"result":"refused","code":"pairing_locked","data":{"retry_after_sec":60,"x":)" + brackets(100) + "}}";
        CHECK(fcc_reply_retry_after_sec(deep.c_str()) == 0);   // deeper than the library's 32 levels: discarded
        CHECK(fcc_reply_retry_after_sec(R"({"result":"refused","code":"pairing_locked","data":{"retry_after_sec":1}})") == 1);
        CHECK(fcc_reply_retry_after_sec(R"({"result":"refused","code":"pairing_locked","data":{"retry_after_sec":900,"x":1},"y":2})") == 900);
    }
    {   // the hello summary: what a pairing screen may rely on, whatever the Core sends
        auto sum = [](const std::string& h) { return fcc::hello_summary(json::parse(h, nullptr, false)); };
        const std::string base = R"("type":"hello","protocol":"fidenne-core.1","core_id":")" + std::string(64, 'a') + R"(")";
        json s = sum("{" + base + R"(,"pairing_open":true})");   // a v1 Core
        CHECK(S(s, "core_id") == std::string(64, 'a') && S(s, "protocol") == "fidenne-core.1" && O(s, "pairing_open") == true &&
              O(s, "claimed").is_null() && O(s, "features").is_array() && O(s, "features").empty());
        s = sum("{" + base + R"(,"pairing_open":false,"claimed":false,"features":["admin.1","pair.approve.1"]})");
        CHECK(O(s, "pairing_open") == false && O(s, "claimed") == false && str_list(O(s, "features")) == std::vector<std::string>({"admin.1", "pair.approve.1"}));
        s = sum("{" + base + R"(,"claimed":true})");
        CHECK(O(s, "claimed") == true && O(s, "pairing_open") == false);
        s = sum("{" + base + R"(,"pairing_open":1,"claimed":"yes","features":"admin.1"})");   // wrong types: closed / unknown / v1
        CHECK(O(s, "pairing_open") == false && O(s, "claimed").is_null() && O(s, "features").empty());
        s = sum("{" + base + R"(,"features":["admin.1",7,null,["x"],")" + std::string(65, 'f') + R"(","events.1"]})");   // junk entries dropped
        CHECK(str_list(O(s, "features")) == std::vector<std::string>({"admin.1", "events.1"}));
        std::string many = "[";
        for (int i = 0; i < 65; ++i) many += (i ? ",\"f\"" : "\"f\"");
        s = sum("{" + base + R"(,"features":)" + many + "]}");   // more than 64: none (the session's own bound)
        CHECK(O(s, "features").empty());
        s = fcc::hello_summary(json(7));
        CHECK(S(s, "core_id").empty() && O(s, "claimed").is_null() && O(s, "pairing_open") == false);
    }
}

// ------------------------------------------------------------------------------------------------- golden vectors ---
// tests/contract/*.json (contract v1.1, docs/PROTOCOL.md §8.5) for every word this library speaks: pair, auth,
// pair.request, pair.reveal, events.subscribe / .unsubscribe and their pushes, device.forget, the hello, refusal codes.

#ifdef FCC_CONTRACT_DIR
bool load_vec(const char* name, json& out) {
    const std::string path = std::string(FCC_CONTRACT_DIR) + "/" + name;
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) { std::printf("cannot open %s\n", path.c_str()); return false; }
    std::string s;
    char buf[65536];
    while (size_t n = std::fread(buf, 1, sizeof buf, f)) s.append(buf, n);
    std::fclose(f);
    out = json::parse(s, nullptr, false);
    return out.is_object();
}
std::string unhex(const std::string& h) {
    std::string o;
    for (size_t i = 0; i + 1 < h.size(); i += 2) o.push_back(char(std::stoi(h.substr(i, 2), nullptr, 16)));
    return o;
}
const uint8_t* U(const std::string& s) { return reinterpret_cast<const uint8_t*>(s.data()); }

// The argument formats of words.json the library produces (b64url, b64url32, p256spki, id26, name, enum).
bool arg_format_ok(const json& spec, const json& v) {
    const std::string type = S(spec, "type");
    if (type == "str_list") {
        if (!v.is_array()) return false;
        for (const auto& x : v) if (!x.is_string()) return false;
        return true;
    }
    if (type != "str" || !v.is_string()) return type == "object" ? v.is_object() : false;
    const std::string s = v.get<std::string>(), fmt = S(spec, "format");
    const json& en = O(spec, "enum");
    if (en.is_array()) {
        bool in = false;
        for (const auto& e : en) if (e.is_string() && e.get<std::string>() == s) in = true;
        if (!in) return false;
    }
    if (fmt.empty()) return true;
    auto raw = fcc::base64url_decode(s);
    uint8_t pt[65];
    if (fmt == "b64url") return !s.empty() && raw.has_value();
    if (fmt == "b64url32") return raw && raw->size() == 32;
    if (fmt == "p256spki") return raw && fcc::p256_from_spki(raw->data(), raw->size(), pt);
    if (fmt == "id26") return fcc::is_id26(s);
    if (fmt == "name") return fcc::name_ok(s);
    return false;
}
// A request the library wrote, checked against its word in words.json: known keys only, required keys present, formats.
bool request_matches_word(const json& words, const std::string& wire) {
    const json rq = json::parse(wire, nullptr, false);
    const std::string cmd = S(rq, "cmd");
    for (const auto& w : O(words, "words")) {
        if (S(w, "name") != cmd) continue;
        const json& spec = O(w, "args");
        const json& args = O(rq, "args");
        if (!spec.is_object() || !args.is_object()) return false;
        for (auto it = args.begin(); it != args.end(); ++it)
            if (spec.find(it.key()) == spec.end() || !arg_format_ok(spec[it.key()], it.value())) return false;
        for (auto it = spec.begin(); it != spec.end(); ++it) {
            const json& req = O(it.value(), "required");
            if (req.is_boolean() && req.get<bool>() && args.find(it.key()) == args.end()) return false;
        }
        return true;
    }
    return false;
}
const json* word(const json& words, const char* name) {
    for (const auto& w : O(words, "words")) if (S(w, "name") == name) return &w;
    return nullptr;
}
std::vector<std::string> strs(const json& a) {
    std::vector<std::string> v;
    if (a.is_array()) for (const auto& x : a) if (x.is_string()) v.push_back(x.get<std::string>());
    return v;
}

void vectors_pairing(const json& pv) {
    const json& labels = O(pv, "labels");
    CHECK(S(labels, "pair_client") == "fidenne-pair-c1" && S(labels, "pair_server") == "fidenne-pair-s1" && S(labels, "sas_commit") == "fidenne-sas-c1" &&
          S(labels, "sas") == "fidenne-sas-v1" && S(labels, "approve_server") == "fidenne-pair-s2" && S(labels, "request_sig") == "fidenne-pair-r1");
    int n = 0;
    for (const auto& v : O(pv, "code_normalize")) {
        char out[13];
        const uint32_t r = fcc_normalize_pair_code(S(v, "in").c_str(), out);
        const json& want = O(v, "out");
        CHECK(want.is_null() ? r == FCC_ERR_ARG : (r == FCC_OK && want.is_string() && want.get<std::string>() == out));
        ++n;
    }
    CHECK(n >= 5);
    n = 0;
    for (const auto& v : O(pv, "pair")) {
        char norm[13];
        CHECK(fcc_normalize_pair_code(S(v, "typed_code").c_str(), norm) == FCC_OK && S(v, "normalized_code") == norm);
        const std::string ex = unhex(S(v, "exporter_hex")), der = unhex(S(v, "device_pub_der_hex"));
        const auto proof = fcc::pair_proof(norm, U(ex), U(der), der.size());
        CHECK(b64(proof.data(), 32) == S(v, "proof_b64url"));
        const auto sp = fcc::pair_server_proof(reinterpret_cast<const uint8_t*>(norm), 12, "fidenne-pair-s1", U(ex), S(v, "core_id"), S(v, "device_id"));
        CHECK(b64(sp.data(), 32) == S(v, "server_proof_b64url"));
        ++n;
    }
    CHECK(n >= 3);
    n = 0;
    for (const auto& v : O(pv, "sas")) {
        const std::string ex = unhex(S(v, "exporter_hex")), der = unhex(S(v, "device_pub_der_hex"));
        const std::string dn = unhex(S(v, "device_nonce_hex")), cn = unhex(S(v, "core_nonce_hex"));
        uint8_t commit[32], key[32];
        char sas[7];
        CHECK(fcc_pair_commit(U(dn), commit) == FCC_OK && b64(commit, 32) == S(v, "commit_b64url"));
        CHECK(fcc_pair_sas(U(ex), S(v, "core_id").c_str(), U(der), U(dn), U(cn), key, sas) == FCC_OK);
        CHECK(fcc::to_hex(key, 32) == S(v, "sas_key_hex") && S(v, "sas") == sas);
        CHECK(S(v, "sas_display") == std::string(sas, 3) + " " + std::string(sas + 3, 3));
        const auto sp = fcc::pair_server_proof(key, 32, "fidenne-pair-s2", U(ex), S(v, "core_id"), S(v, "device_id"));
        CHECK(b64(sp.data(), 32) == S(v, "server_proof_b64url"));
        const fcc::Bytes msg = fcc::request_sig_msg(U(ex), S(v, "core_id"), U(dn));
        CHECK(fcc::to_hex(msg.data(), msg.size()) == S(v, "request_sig_msg_hex"));
        ++n;
    }
    CHECK(n >= 2);
    // the formats the library sends: p256spki (from fcc_spki_from_p256) and name (checked before sending; NFC is the app's)
    int nfc_only = 0;
    n = 0;
    for (const auto& v : O(pv, "format_cases")) {
        const std::string fmt = S(v, "format"), val = S(v, "value");
        const json& valid = O(v, "valid");
        if (!valid.is_boolean()) { CHECK(false); continue; }
        if (fmt == "p256spki") {
            auto raw = fcc::base64url_decode(val);
            uint8_t pt[65];
            CHECK((raw && fcc::p256_from_spki(raw->data(), raw->size(), pt)) == valid.get<bool>());
            ++n;
        } else if (fmt == "name") {
            if (val == "e\xcc\x81") { ++nfc_only; CHECK(!valid.get<bool>() && fcc::name_ok(val)); continue; }
            CHECK(fcc::name_ok(val) == valid.get<bool>());
            ++n;
        }
    }
    CHECK(n >= 10 && nfc_only == 1);   // a new NFC-only case needs a look: this library has no Unicode tables
}

void vectors_words_and_messages(const json& words, const json& msgs, const json& codes) {
    std::vector<std::string> known;
    for (const auto& c : O(codes, "codes")) known.push_back(c.is_string() ? c.get<std::string>() : S(c, "code"));
    auto is_known = [&](const std::string& c) { for (auto& k : known) if (k == c) return true; return false; };
    CHECK(known.size() >= 29);
    // the requests this library writes match their words
    {
        Approval a(1);
        CHECK(a.sent.size() == 2 && request_matches_word(words, a.sent[0]) && request_matches_word(words, a.sent[1]));
        Client p;
        hello_v11(p);
        p.take_output();
        CHECK(fcc_control_pair(p.s, kPairCode, test_point()) == FCC_OK);
        const auto pw = client_texts(p.take_output());
        CHECK(pw.size() == 1 && request_matches_word(words, pw[0]));
        Client au;
        hello_v11(au);
        au.take_output();
        CHECK(fcc_control_auth(au.s, "mgv4j81g0p579gqhwpm80zhfsx", "7jpfSuvaej_YS4y3jWrg9G5DwvDgyD5jnTEf_sIB51I", &test_sign, nullptr) == FCC_OK);
        const auto aw = client_texts(au.take_output());
        CHECK(aw.size() == 1 && request_matches_word(words, aw[0]));
    }
    // every refusal of the client-side words is a known code and reaches the app whole, the session alive
    for (const char* w : {"pair", "auth", "pair.request", "pair.reveal", "events.subscribe", "events.unsubscribe", "device.forget"}) {
        const json* wd = word(words, w);
        CHECK(wd != nullptr);
        if (!wd) continue;
        for (const auto& code : strs(O(*wd, "refusals"))) CHECK(is_known(code));
    }
    int cases = 0;
    for (const auto& c : O(msgs, "cases")) {
        const std::string w = S(c, "word"), result = S(c, "result"), as = S(c, "as"), code = S(c, "code");
        const json& data = O(c, "data");
        if (result == "refused") CHECK(is_known(code));
        if (w == "pair.request" && as == "unauth") {
            ++cases;
            const json& schema = O(c, "schema_violation");
            if (schema.is_boolean() && schema.get<bool>()) {
                // what the Core refuses as bad_request the library never sends: a bad name or no name is refused here,
                // and device_pub / commit are built by the library itself
                const json& args = O(c, "args");
                const std::string name = S(args, "name");
                if (args.find("name") == args.end() || !fcc::name_ok(name)) {
                    SignRec r;
                    Client x;
                    hello_v11(x);
                    CHECK(fcc_control_pair_request(x.s, test_point(), test_nonce(), name.c_str(), "android", &rec_sign, &r) == FCC_ERR_ARG);
                } else {
                    CHECK(!request_matches_word(words, json({{"cmd", "pair.request"}, {"args", args}}).dump()));
                }
                continue;
            }
            if (result == "accepted") {
                Approval a(0);
                a.accept(data.dump());
                CHECK(a.sent.size() == 2 && !a.c.done() && request_matches_word(words, a.sent[1]) &&
                      S(O(json::parse(a.sent[1], nullptr, false), "args"), "request_id") == S(data, "request_id"));
            } else if (result == "refused") {
                Approval a(0);
                const std::string r = json({{"id", 1}, {"result", "refused"}, {"code", code}}).dump();
                a.c.text(r);
                CHECK(a.c.ev.size() == 1 && a.c.ev[0].type == FCC_EV_REPLY && code_of(a.c.ev[0].json) == code && !a.c.done());
            }
        }
        if (w == "pair.reveal" && as == "unauth") {
            ++cases;
            if (result == "accepted") {
                Approval a(1);
                a.c.text(json({{"id", 2}, {"result", "accepted"}, {"data", data}}).dump());
                CHECK(a.c.ev.size() == 1 && a.c.ev[0].type == FCC_EV_PAIR_PENDING);
            } else if (result == "ok") {
                // the vector's server_proof belongs to the vector's Core and exporter: from this session it must be refused
                Approval a(2);
                a.c.text(json({{"id", 2}, {"result", "ok"}, {"data", data}}).dump());
                CHECK(a.c.failed_with("server_proof_invalid"));
                const json* wd = word(words, "pair.reveal");
                if (wd) for (const auto& k : strs(O(O(*wd, "reply_keys"), "ok"))) CHECK(data.find(k) != data.end());
            } else if (result == "refused") {
                for (int stage = 1; stage <= 2; ++stage) {
                    Approval a(stage);
                    a.c.ev.clear();
                    a.c.text(json({{"id", 2}, {"result", "refused"}, {"code", code}}).dump());
                    CHECK(a.c.ev.size() == 1 && a.c.ev[0].type == FCC_EV_REPLY && code_of(a.c.ev[0].json) == code && !a.c.done());
                }
            }
        }
        if (w == "pair" && as == "unauth" && result == "ok") {
            ++cases;
            Client p;   // another Core's proof: refused
            p.signed_in_flow(true);
            p.text(json({{"id", 1}, {"result", "ok"}, {"data", data}}).dump());
            CHECK(p.failed_with("server_proof_invalid"));
        }
        if ((w == "events.subscribe" || w == "events.unsubscribe") && as != "unauth") {
            ++cases;
            Client e;
            hello_v11(e);
            int64_t id = 0;
            const json& args = O(c, "args");
            CHECK(fcc_control_request(e.s, w.c_str(), args.is_object() ? args.dump().c_str() : "{}", &id) == (args.is_object() ? FCC_OK : FCC_ERR_ARG));
            if (!args.is_object()) continue;
            e.ev.clear();
            json reply = {{"id", id}, {"result", result}};
            if (result == "refused") reply["code"] = code; else reply["data"] = data;
            e.text(reply.dump());
            CHECK(e.ev.size() == 1 && e.ev[0].type == FCC_EV_REPLY && !e.done());
            // afterwards exactly the confirmed topics are delivered
            const std::vector<std::string> now = result == "ok" ? strs(O(data, "topics")) : std::vector<std::string>();
            int64_t seq = 0;
            for (const char* t : {"scan", "health", "devices", "pairing"}) {
                json d = json::object();
                if (std::string(t) == "scan") d = {{"root_id", nullptr}, {"phase", "done"}, {"files_seen", 0}, {"files_done", 0}, {"errors", 0}, {"percent", nullptr}};
                if (std::string(t) == "health") d = {{"warnings", json::array()}, {"scanning", false}, {"roots_online", 1}, {"roots_offline", 0}, {"active_streams", 0}};
                if (std::string(t) == "devices") d = {{"change", "online"}, {"device_id", "mgv4j81g0p579gqhwpm80zhfsx"}};
                if (std::string(t) == "pairing") d = {{"change", "window_opened"}};
                const size_t before = e.ev.size();
                e.text(json({{"type", "event"}, {"topic", t}, {"seq", ++seq}, {"lost", 0}, {"data", d}}).dump());
                bool want = false;
                for (auto& x : now) if (x == t) want = true;
                CHECK(e.ev.size() == before + (want ? 1 : 0) && !e.done());
            }
        }
        if (w == "device.forget" && as != "unauth" && result == "ok") {
            ++cases;
            Client f;
            hello_v11(f);
            int64_t id = 0;
            CHECK(fcc_control_request(f.s, "device.forget", O(c, "args").dump().c_str(), &id) == FCC_OK);
        }
    }
    CHECK(cases >= 30);
}

void vectors_events(const json& ev) {
    const json& topics = O(ev, "topics");
    CHECK(topics.is_object() && topics.size() == 4);
    const std::string all = R"(["scan","health","devices","pairing"])";
    auto subscribed = [&](Client& c) {
        hello_v11(c);
        int64_t id = 0;
        fcc_control_request(c.s, "events.subscribe", (R"({"topics":)" + all + "}").c_str(), &id);
        c.text("{\"id\":" + std::to_string(id) + R"(,"result":"ok","data":{"topics":)" + all + "}}");
        c.ev.clear();
    };
    {   // every valid frame is delivered whole, in order
        Client c;
        subscribed(c);
        size_t n = 0;
        for (const auto& f : O(ev, "frames")) {
            const std::string s = f.dump();
            c.text(s);
            ++n;
            CHECK(c.ev.size() == n && c.ev.back().type == FCC_EV_EVENT && c.ev.back().json == s && !c.done());
        }
        CHECK(n >= 8);
        // every topic and every pairing change of the vectors' topic table has a shape this library accepts
        for (auto it = topics.begin(); it != topics.end(); ++it) CHECK(it.key() == "scan" || it.key() == "health" || it.key() == "devices" || it.key() == "pairing");
        CHECK(strs(O(O(O(topics, "pairing"), "enums"), "change")).size() == 8 && strs(O(O(topics, "pairing"), "dropped_reasons")).size() == 3);
    }
    {   // the pairing/dropped event with each reason
        Client c;
        subscribed(c);
        int64_t seq = 0;
        for (const auto& r : strs(O(O(topics, "pairing"), "dropped_reasons"))) {
            c.text(json({{"type", "event"}, {"topic", "pairing"}, {"seq", ++seq}, {"lost", 0},
                         {"data", {{"change", "dropped"}, {"request_id", "3456k30c8tk66vh1fgg94088rx"}, {"reason", r}}}}).dump());
            CHECK(!c.ev.empty() && c.ev.back().type == FCC_EV_EVENT && !c.done());
        }
        CHECK(c.ev.size() == 3);
    }
    {   // unknown_value_frames: open enum values, dropped and counted, the session stays
        int u = 0;
        for (const auto& f : O(O(ev, "unknown_value_frames"), "frames")) {
            Client c;
            subscribed(c);
            c.text(O(f, "frame").dump());
            CHECK(c.ev.empty() && !c.done() && fcc_session_events_ignored(c.s) == 1);
            ++u;
        }
        CHECK(u >= 2);
    }
    int n = 0;
    for (const auto& bad : O(ev, "invalid_frames")) {   // never delivered as a push
        Client c;
        subscribed(c);
        c.text(O(bad, "frame").dump());
        bool pushed = false;
        for (auto& e : c.ev) if (e.type == FCC_EV_EVENT) pushed = true;
        if (pushed) std::printf("  delivered invalid frame: %s\n", S(bad, "why").c_str());
        CHECK(!pushed);
        ++n;
    }
    CHECK(n >= 9);
}

void vectors_compat(const json& cp) {
    int n = 0;
    for (const auto& h : O(cp, "hellos")) {
        Client c;
        json hello = O(h, "hello");
        // core_id must equal the key seen in TLS: put this session's own in its place
        if (hello.is_object() && hello.find("core_id") != hello.end()) hello["core_id"] = c.core_id();
        c.text(hello.dump());
        const json& ok = O(h, "v1_client_accepts");
        const bool ready = !c.ev.empty() && c.ev[0].type == FCC_EV_READY;
        CHECK(ok.is_boolean() && ready == ok.get<bool>());
        if (ready) {
            // client gating: a feature the hello does not name is never used
            std::vector<std::string> f = strs(O(hello, "features"));
            auto has = [&](const char* x) { for (auto& s : f) if (s == x) return true; return false; };
            int64_t id = 0;
            SignRec r;
            CHECK((fcc_control_request(c.s, "events.subscribe", R"({"topics":["scan"]})", &id) == FCC_ERR_UNSUPPORTED) == !has("events.1"));
            CHECK((fcc_control_request(c.s, "admin.status", "{}", &id) == FCC_ERR_UNSUPPORTED) == !has("admin.1"));
            CHECK((fcc_control_pair_request(c.s, test_point(), test_nonce(), "n", "ios", &rec_sign, &r) == FCC_ERR_UNSUPPORTED) == !has("pair.approve.1"));
        }
        ++n;
    }
    CHECK(n >= 5);
    bool approve = false;
    for (const auto& g : O(cp, "client_gating")) if (S(g, "feature") == "pair.approve.1") approve = true;
    CHECK(approve);
}

// The pairing UI words against the golden vectors: the hello summary and the feature gate over compat.json's hellos, name /
// platform of every `pair` case in messages.json (a schema violation is refused here; a valid one reaches the wire in the shape
// words.json gives, and only to a Core that names admin.1), and retry_after_sec of every refused pair.
void vectors_pairing_ui(const json& words, const json& msgs, const json& cp) {
    int hellos = 0;
    for (const auto& h : O(cp, "hellos")) {
        if (!(O(h, "v1_client_accepts").is_boolean() && O(h, "v1_client_accepts").get<bool>())) continue;
        const json& hello = O(h, "hello");
        const json s = fcc::hello_summary(hello);
        CHECK(O(s, "core_id") == O(hello, "core_id") && O(s, "protocol") == "fidenne-core.1");
        CHECK(O(s, "pairing_open") == O(hello, "pairing_open"));
        CHECK(hello.find("claimed") != hello.end() ? O(s, "claimed") == O(hello, "claimed") : O(s, "claimed").is_null());
        CHECK(hello.find("features") != hello.end() ? O(s, "features") == O(hello, "features") : (O(s, "features").is_array() && O(s, "features").empty()));
        // and the session agrees about the feature that gates name / platform
        Client c;
        json hl = hello;
        hl["core_id"] = c.core_id();
        c.text(hl.dump());
        c.take_output();
        bool admin = false;
        for (const auto& f : str_list(O(hello, "features"))) if (f == "admin.1") admin = true;
        CHECK(fcc_session_has_feature(c.s, "admin.1") == (admin ? 1 : 0));
        CHECK(fcc_control_pair_ex(c.s, kPairCode, test_point(), "Living room Mac", "macos") == FCC_OK);
        const auto w = client_texts(c.take_output());
        CHECK(w.size() == 1 && request_matches_word(words, w[0]) && (O(json::parse(w[0], nullptr, false), "args").size() == (admin ? 4u : 2u)));
        ++hellos;
    }
    CHECK(hellos >= 3);
    // platform enum of the word: all six accepted
    const json* pw = word(words, "pair");
    CHECK(pw != nullptr);
    if (pw) {
        const std::vector<std::string> en = str_list(O(O(O(*pw, "args"), "platform"), "enum"));
        CHECK(en.size() == 6);
        for (const auto& p : en) {
            Client c;
            hello_with(c, R"(["admin.1"])");
            c.take_output();
            CHECK(fcc_control_pair_ex(c.s, kPairCode, test_point(), "n", p.c_str()) == FCC_OK);
        }
    }
    int named = 0, locked = 0, with_wait = 0;
    for (const auto& c : O(msgs, "cases")) {
        if (S(c, "word") != "pair" || S(c, "as") != "unauth") continue;
        const json& args = O(c, "args");
        const bool has_meta = args.is_object() && (args.find("name") != args.end() || args.find("platform") != args.end());
        if (has_meta) {
            ++named;
            const std::string name = S(args, "name"), plat = S(args, "platform");
            const json& sv = O(c, "schema_violation");
            const bool bad = sv.is_boolean() && sv.get<bool>();
            Client a;
            hello_with(a, R"(["admin.1"])");
            a.take_output();
            if (bad && !name.empty()) {
                CHECK(fcc_control_pair_ex(a.s, kPairCode, test_point(), name.c_str(), plat.c_str()) == FCC_ERR_ARG);
            } else if (bad && args.find("name") != args.end()) {
                // The empty name of the vector: the C API reads "" as "left out", so it never reaches the wire as an empty name.
                CHECK(fcc_control_pair_ex(a.s, kPairCode, test_point(), name.c_str(), plat.c_str()) == FCC_OK);
                const auto w = client_texts(a.take_output());
                CHECK(w.size() == 1 && O(O(json::parse(w[0], nullptr, false), "args"), "name").is_null());
            } else if (bad) {
                CHECK(fcc_control_pair_ex(a.s, kPairCode, test_point(), name.c_str(), plat.c_str()) == FCC_ERR_ARG);
            } else {
                CHECK(fcc_control_pair_ex(a.s, kPairCode, test_point(), name.c_str(), plat.c_str()) == FCC_OK);
                const auto w = client_texts(a.take_output());
                CHECK(w.size() == 1 && request_matches_word(words, w[0]));
            }
        }
        if (S(c, "result") != "refused") continue;
        const std::string code = S(c, "code");
        const json& data = O(c, "data");
        Client p;
        hello_with(p, R"(["admin.1"])");
        p.take_output();
        p.ev.clear();
        CHECK(fcc_control_pair_ex(p.s, kPairCode, test_point(), "n", "windows") == FCC_OK);
        p.take_output();
        json reply = {{"id", 1}, {"result", "refused"}, {"code", code}};
        if (data.is_object()) reply["data"] = data;
        p.text(reply.dump());
        CHECK(p.ev.size() == 1 && p.ev[0].type == FCC_EV_REPLY && !p.done());
        const json& ra = O(data, "retry_after_sec");
        const int64_t want = code == "pairing_locked" && ra.is_number_integer() && ra.get<int64_t>() >= 1 && ra.get<int64_t>() <= 900 ? ra.get<int64_t>() : 0;
        CHECK(!p.ev.empty() && fcc_reply_retry_after_sec(p.ev[0].json.c_str()) == want);
        if (code == "pairing_locked") ++locked;
        if (want) ++with_wait;
    }
    CHECK(named >= 5 && locked >= 3 && with_wait >= 2);
}

void contract_vectors() {
    json pv, words, msgs, codes, ev, cp;
    const bool ok = load_vec("pairing_vectors.json", pv) && load_vec("words.json", words) && load_vec("messages.json", msgs) &&
                    load_vec("refusal_codes.json", codes) && load_vec("events.json", ev) && load_vec("compat.json", cp);
    CHECK(ok);
    if (!ok) return;
    CHECK(S(pv, "version") == "1.1" && S(words, "version") == "1.1" && S(ev, "version") == "1.1");
    vectors_pairing(pv);
    vectors_words_and_messages(words, msgs, codes);
    vectors_events(ev);
    vectors_compat(cp);
    vectors_pairing_ui(words, msgs, cp);
}
#else
void contract_vectors() { std::printf("vectors: no FCC_CONTRACT_DIR in this build (vendored copy); skipped\n"); }
#endif

} // namespace

int main(int argc, char** argv) {
    // No argument: everything. Otherwise a group ("normal", "hostile") or one case by name.
    const std::string group = argc > 1 ? argv[1] : "all";
    struct Case { const char* group; const char* name; void (*run)(); };
    const Case cases[] = {
        {"normal", "hello_and_framing", normal_hello_and_framing},
        {"normal", "binary_follows", normal_binary_follows},
        {"normal", "sign_in", normal_sign_in},
        {"normal", "pairing", normal_pairing},
        {"normal", "stream", normal_stream},
        {"hostile", "review_inputs", hostile_review_inputs},
        {"hostile", "binary_follows_types", hostile_binary_follows_types},
        {"hostile", "depth_limit", hostile_depth_limit},
        {"hostile", "sign_in_fields", hostile_sign_in_fields},
        {"contract", "stream_end", contract_stream_end},
        {"contract", "events", contract_events},
        {"contract", "pair_request", contract_pair_request},
        {"contract", "app_strings", contract_app_strings},
        {"contract", "pairing_ui", contract_pairing_ui},
        {"vectors", "golden_vectors", contract_vectors},
    };
    int ran = 0;
    for (const auto& c : cases) {
        if (group != "all" && group != c.group && group != c.name) continue;
        c.run();
        ++ran;
    }
    CHECK(ran > 0);
    std::printf("fcc-session [%s]: %d checks, %d failures\n", group.c_str(), checks, failures);
    return failures == 0 ? 0 : 1;
}
