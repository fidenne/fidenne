// SPDX-License-Identifier: Apache-2.0
// Sans-I/O client sessions for fidenne-core.1 (/control) and
// fidenne-stream.1 (/stream): HTTP upgrade, RFC 6455 client framing,
// hello / pairing / auth, request correlation and stream messages.
#include "fidenne_core_client.h"
#include "fcc_crypto.hpp"
#include "fcc_hello.hpp"
#include "fcc_proto.hpp"
#include "json.hpp"

#include <algorithm>
#include <cstring>
#include <deque>
#include <random>
#include <set>

using json = nlohmann::json;
using fcc::Bytes;

namespace {

constexpr size_t kMaxText = 64 * 1024;         // spec: control messages are at most 64 KiB
constexpr size_t kMaxBinary = 4u << 20;        // artwork (2 MiB cap) and stream chunks (64 KiB)
constexpr size_t kMaxHead = 8192;
// Server JSON nests at most this many levels (security review 2026-12-21, CORE-P2). nlohmann's parser is iterative but
// its copy and dump() recurse, so a 64 KiB message of brackets could exhaust the stack. Valid messages nest a few levels.
constexpr int kMaxDepth = 32;
// pair.request: the Core expires a request after 120 s (§7.3); anything above this bound is a broken reply.
constexpr int64_t kMaxExpiresSec = 600;

// Parses one server message; deeper than kMaxDepth or malformed gives a discarded value. Never throws or aborts.
json parse_server_json(const std::string& m) {
    bool too_deep = false;
    json j = json::parse(m, [&too_deep](int depth, json::parse_event_t ev, json&) {
        if ((ev == json::parse_event_t::object_start || ev == json::parse_event_t::array_start) && depth >= kMaxDepth) {
            too_deep = true;
            return false;
        }
        return true;
    }, false);
    return too_deep ? json(json::value_t::discarded) : j;
}

std::string jstr(const json& j, const char* k) {
    if (!j.is_object()) return {};
    auto it = j.find(k);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}
bool jint(const json& j, const char* k, int64_t& out) {
    if (!j.is_object()) return false;
    auto it = j.find(k);
    if (it == j.end() || !it->is_number_integer()) return false;
    out = it->get<int64_t>();
    return true;
}
bool is_hex64(const std::string& s) {
    if (s.size() != 64) return false;
    for (char c : s) if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}
std::string lower(std::string s) { for (auto& c : s) if (c >= 'A' && c <= 'Z') c = char(c + 32); return s; }
std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) --b;
    return s.substr(a, b - a);
}
Bytes bytes_of(const std::string& s) { return Bytes(s.begin(), s.end()); }
void append(Bytes& b, const void* p, size_t n) { const uint8_t* q = static_cast<const uint8_t*>(p); b.insert(b.end(), q, q + n); }
void append(Bytes& b, const std::string& s) { b.insert(b.end(), s.begin(), s.end()); }

struct Ev {
    uint32_t type = FCC_EV_NONE;
    int64_t id = 0;
    std::string json;
    std::string data;
    bool has_json = false, has_data = false;
};

} // namespace

struct fcc_session {
    enum class Kind { Control, Stream } kind;
    enum class St { WaitTls, WaitUpgrade, Open, Done } st = St::WaitTls;
    std::string host, expected_core_id, observed_core_id, ticket, ws_key, path, proto;
    uint8_t exporter[32] = {0};
    std::string in, out;
    int msg_op = -1;
    std::string msg;
    bool ready = false;
    bool stream_started = false;
    uint64_t stream_bytes = 0;
    Bytes nonce;
    int64_t next_id = 1;
    int64_t awaiting_binary_id = 0;
    std::string awaiting_json;
    int64_t pair_id = 0, auth_id = 0;
    std::string pair_code;
    Bytes pair_pub_spki;
    // Pairing by approval (contract v1.1 §7.3): pair.request with the commit, then pair.reveal, whose id gets two replies.
    enum class Pr { None, Requested, Revealed, Pending } pr = Pr::None;
    int64_t pr_request_id = 0, pr_reveal_id = 0;
    uint8_t pr_spki[fcc::kSpkiLen] = {0};
    uint8_t pr_nonce[32] = {0};
    uint8_t pr_key[32] = {0};   // sas_key, once core_nonce is known
    std::string pr_sig;   // base64url DER over the reveal message, signed when the app asked
    std::string pr_reveal_request;   // the Core's request_id
    int64_t pr_expires = 0;
    // hello.features (v1.1, §8.4); a v1 Core sends none.
    std::set<std::string> features;
    // events.1 (§6): the topics the Core last confirmed (events.subscribe / .unsubscribe reply), and the last push seq.
    std::set<int64_t> topic_reqs;
    std::set<std::string> topics;
    int64_t last_seq = 0;
    uint64_t events_ignored = 0;   // subscribed pushes dropped for an enum value this build does not know
    // SHA-256 of every device_nonce this session committed to: a nonce is never used twice (a reused, once-revealed nonce
    // would let a machine in the middle know it before committing, defeating commit-reveal).
    std::set<std::string> used_nonces;
    bool close_sent = false;
    std::deque<Ev> q;
    Ev cur;
    std::mt19937_64 rng{std::random_device{}()};

    void push(uint32_t type, int64_t id = 0, const std::string* j = nullptr, const std::string* d = nullptr) {
        Ev e;
        e.type = type; e.id = id;
        if (j) { e.json = *j; e.has_json = true; }
        if (d) { e.data = *d; e.has_data = true; }
        q.push_back(std::move(e));
    }
    uint32_t fail(const std::string& code, uint32_t status = FCC_ERR_PROTOCOL, uint16_t close_code = 1002) {
        if (st == St::Done) return status;
        std::string j = json({{"code", code}}).dump();
        push(FCC_EV_FAILED, 0, &j);
        if (st == St::Open) send_close(close_code);
        st = St::Done;
        return status;
    }
    void send_frame(uint8_t op, const void* p, size_t n) {
        uint8_t h[14];
        size_t hl = 0;
        h[hl++] = uint8_t(0x80 | op);
        if (n < 126) h[hl++] = uint8_t(0x80 | n);
        else if (n <= 0xFFFF) { h[hl++] = 0x80 | 126; h[hl++] = uint8_t(n >> 8); h[hl++] = uint8_t(n); }
        else { h[hl++] = 0x80 | 127; for (int i = 7; i >= 0; --i) h[hl++] = uint8_t(uint64_t(n) >> (8 * i)); }
        uint32_t r = uint32_t(rng());
        uint8_t m[4] = {uint8_t(r), uint8_t(r >> 8), uint8_t(r >> 16), uint8_t(r >> 24)};
        out.append(reinterpret_cast<char*>(h), hl);
        out.append(reinterpret_cast<char*>(m), 4);
        size_t base = out.size();
        out.append(static_cast<const char*>(p), n);
        for (size_t i = 0; i < n; ++i) out[base + i] = char(out[base + i] ^ m[i & 3]);
    }
    void send_text(const std::string& s) { send_frame(0x1, s.data(), s.size()); }
    void send_close(uint16_t code) {
        if (close_sent) return;
        close_sent = true;
        uint8_t b[2] = {uint8_t(code >> 8), uint8_t(code)};
        send_frame(0x8, b, 2);
    }

    uint32_t tls_ready_point(const uint8_t point[65], const uint8_t ex[32]) {
        if (st != St::WaitTls) return FCC_ERR_STATE;
        uint8_t spki[fcc::kSpkiLen];
        if (!ex || !fcc::spki_from_p256(point, spki)) { st = St::Done; return FCC_ERR_ARG; }
        auto d = fcc::sha256(spki, sizeof spki);
        observed_core_id = fcc::to_hex(d.data(), 32);
        if (!expected_core_id.empty() && observed_core_id != expected_core_id) { st = St::Done; return FCC_ERR_PIN; }
        std::memcpy(exporter, ex, 32);
        uint8_t kb[16];
        for (int i = 0; i < 16; i += 8) { uint64_t r = rng(); std::memcpy(kb + i, &r, 8); }
        ws_key = fcc::base64_std(kb, 16);
        out += "GET " + path + " HTTP/1.1\r\nHost: " + host + "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
               "Sec-WebSocket-Key: " + ws_key + "\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Protocol: " + proto + "\r\n\r\n";
        st = St::WaitUpgrade;
        return FCC_OK;
    }

    uint32_t parse_upgrade(bool& progressed) {
        size_t e = in.find("\r\n\r\n");
        if (e == std::string::npos) { progressed = false; return in.size() > kMaxHead ? fail("bad_upgrade") : FCC_OK; }
        std::string head = in.substr(0, e + 2);
        in.erase(0, e + 4);
        size_t p = head.find("\r\n");
        std::string start = head.substr(0, p);
        if (start.rfind("HTTP/1.1 101", 0) != 0) return fail("upgrade_refused");
        std::string accept, sub, upg, conn;
        size_t i = p + 2;
        while (i < head.size()) {
            size_t le = head.find("\r\n", i);
            if (le == std::string::npos) break;
            std::string line = head.substr(i, le - i);
            i = le + 2;
            size_t c = line.find(':');
            if (c == std::string::npos) return fail("bad_upgrade");
            std::string k = lower(trim(line.substr(0, c))), v = trim(line.substr(c + 1));
            if (k == "sec-websocket-accept") accept = v;
            else if (k == "sec-websocket-protocol") sub = v;
            else if (k == "upgrade") upg = lower(v);
            else if (k == "connection") conn = lower(v);
        }
        std::string s = ws_key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
        auto d = fcc::sha1(reinterpret_cast<const uint8_t*>(s.data()), s.size());
        if (accept != fcc::base64_std(d.data(), 20) || sub != proto || upg != "websocket" || conn.find("upgrade") == std::string::npos)
            return fail("bad_upgrade");
        st = St::Open;
        if (kind == Kind::Stream) send_text(json({{"ticket", ticket}}).dump(-1, ' ', false, json::error_handler_t::replace));
        progressed = true;
        return FCC_OK;
    }

    // One frame from `in`, if complete.
    uint32_t parse_frame(bool& progressed) {
        progressed = false;
        if (in.size() < 2) return FCC_OK;
        const uint8_t* b = reinterpret_cast<const uint8_t*>(in.data());
        bool fin = b[0] & 0x80;
        uint8_t op = b[0] & 0x0F;
        if (b[0] & 0x70) return fail("ws_rsv");
        if (b[1] & 0x80) return fail("ws_masked");            // server frames are never masked
        uint64_t len = b[1] & 0x7F;
        size_t hl = 2;
        if (len == 126) { if (in.size() < 4) return FCC_OK; len = uint64_t(b[2]) << 8 | b[3]; hl = 4; if (len < 126) return fail("ws_length"); }
        else if (len == 127) {
            if (in.size() < 10) return FCC_OK;
            len = 0;
            for (int i = 0; i < 8; ++i) len = len << 8 | b[2 + i];
            hl = 10;
            if (len >> 63 || len <= 0xFFFF) return fail("ws_length");
        }
        bool control = op & 0x08;
        if (control && (len > 125 || !fin)) return fail("ws_control");
        size_t limit = (msg_op == 0x1 || op == 0x1) ? kMaxText : kMaxBinary;
        if (!control && msg.size() + len > limit) return fail("too_large", FCC_ERR_PROTOCOL, 1009);
        if (in.size() < hl + len) return FCC_OK;
        std::string payload = in.substr(hl, size_t(len));
        in.erase(0, hl + size_t(len));
        progressed = true;
        if (op == 0x9) { send_frame(0xA, payload.data(), payload.size()); return FCC_OK; }
        if (op == 0xA) return FCC_OK;
        if (op == 0x8) {
            send_close(1000);
            if (st != St::Done) { push(FCC_EV_CLOSED); st = St::Done; }
            return FCC_OK;
        }
        if (op == 0x0) { if (msg_op < 0) return fail("ws_continuation"); }
        else if (op == 0x1 || op == 0x2) { if (msg_op >= 0) return fail("ws_interleaved"); msg_op = op; }
        else return fail("ws_opcode");
        msg += payload;
        if (!fin) return FCC_OK;
        int mop = msg_op;
        msg_op = -1;
        std::string m;
        m.swap(msg);
        return mop == 0x1 ? on_text(m) : on_binary(m);
    }

    uint32_t on_text(const std::string& m) {
        json j = parse_server_json(m);
        if (!j.is_object()) return fail("bad_json");
        if (kind == Kind::Stream) {
            std::string t = jstr(j, "type");
            if (t == "stream.start") {
                if (stream_started) return fail("duplicate_stream_start");
                stream_started = true;
                push(FCC_EV_STREAM_START, 0, &m);
            } else if (t == "stream.end") {
                // Ticket refusals can end the stream before start. Preserve the
                // reason for callers, but never accept a spurious completion.
                const auto reason = jstr(j, "reason");
                if (reason.empty()) return fail("bad_stream_end");
                if (reason == "complete") {
                    const auto b = j.find("bytes");
                    if (!stream_started || b == j.end() || !b->is_number_unsigned() || b->get<uint64_t>() != stream_bytes)
                        return fail("bad_stream_end");
                }
                push(FCC_EV_STREAM_END, 0, &m);
                send_close(1000);
                st = St::Done;
            }
            return FCC_OK;   // unknown stream notices are ignored (forward compatible)
        }
        if (!ready) {
            auto nb = fcc::base64url_decode(jstr(j, "nonce"));
            if (jstr(j, "type") != "hello" || jstr(j, "protocol") != "fidenne-core.1" || jstr(j, "core_id") != observed_core_id || !nb || nb->size() != 32)
                return fail("bad_hello");
            nonce = *nb;
            // v1.1 feature names; anything but an array of strings counts as none (a v1 Core).
            const auto fi = j.find("features");
            if (fi != j.end() && fi->is_array() && fi->size() <= 64)
                for (const auto& f : *fi)
                    if (f.is_string() && f.get_ref<const std::string&>().size() <= 64) features.insert(f.get<std::string>());
            ready = true;
            push(FCC_EV_READY, 0, &m);
            return FCC_OK;
        }
        // A server push (events.1) carries "type":"event" and no id. It may arrive between a reply and its binary frame.
        if (jstr(j, "type") == "event" && j.find("id") == j.end()) return on_event(j, m);
        if (awaiting_binary_id) return fail("binary_expected");
        int64_t id = 0;
        jint(j, "id", id);
        std::string result = jstr(j, "result");
        if (id && id == pair_id) { pair_id = 0; return on_pair_reply(j, m); }
        if (id && pr != Pr::None && id == pr_request_id) return on_pair_request_reply(j, m, result);
        if (id && pr != Pr::None && id == pr_reveal_id) return on_pair_reveal_reply(j, m, result);
        const auto data = j.find("data");
        if (id && topic_reqs.erase(id) && result == "ok") {
            // events.subscribe / .unsubscribe: the reply lists every topic subscribed now (§6). Pushes of other topics are dropped.
            if (data == j.end() || !data->is_object()) return fail("bad_topics");
            const auto tl = data->find("topics");
            if (tl == data->end() || !tl->is_array()) return fail("bad_topics");
            std::set<std::string> now;
            for (const auto& t : *tl) {
                if (!t.is_string()) return fail("bad_topics");
                // only topics this build knows (and so can check); others are never delivered
                if (is_known_topic(t.get_ref<const std::string&>())) now.insert(t.get<std::string>());
            }
            topics.swap(now);
        }
        if (id && id == auth_id) {
            auth_id = 0;
            if (result == "ok") {
                // Only the documented fields {"session_gen","core_id"}, and only as scalars: no deep copy or dump of server data.
                json reply = json::object();
                if (data != j.end() && data->is_object()) {
                    for (const char* k : {"session_gen", "core_id", "role"}) {
                        auto f = data->find(k);
                        if (f != data->end() && !f->is_structured()) reply[k] = *f;
                    }
                }
                std::string d = reply.dump();
                push(FCC_EV_AUTHED, id, &d);
                return FCC_OK;
            }
        }
        if (result == "ok" && data != j.end() && data->is_object()) {
            // Type-checked: value("binary_follows", false) aborts (JSON_NOEXCEPTION) when the server sends a non-boolean.
            auto bf = data->find("binary_follows");
            if (bf != data->end() && bf->is_boolean() && bf->get<bool>()) {
                awaiting_binary_id = id ? id : -1;
                awaiting_json = m;
                return FCC_OK;
            }
        }
        push(FCC_EV_REPLY, id, &m);
        return FCC_OK;
    }

    uint32_t on_binary(const std::string& m) {
        if (kind == Kind::Stream) {
            if (!stream_started) return fail("missing_stream_start");
            stream_bytes += m.size();
            push(FCC_EV_STREAM_DATA, 0, nullptr, &m);
            return FCC_OK;
        }
        if (!awaiting_binary_id) return fail("unexpected_binary");
        int64_t id = awaiting_binary_id > 0 ? awaiting_binary_id : 0;
        awaiting_binary_id = 0;
        std::string j;
        j.swap(awaiting_json);
        push(FCC_EV_REPLY, id, &j, &m);
        return FCC_OK;
    }

    uint32_t on_pair_reply(const json& j, const std::string& raw) {
        if (jstr(j, "result") != "ok") { pair_code.clear(); push(FCC_EV_REPLY, jint_or0(j), &raw); return FCC_OK; }
        static const json kEmpty = json::object();   // a reference, never a copy of the server's data
        const auto dit = j.find("data");
        const json& d = dit != j.end() ? *dit : kEmpty;
        std::string device_id = jstr(d, "device_id"), token = jstr(d, "token"), core_id = jstr(d, "core_id");
        auto sp = fcc::base64url_decode(jstr(d, "server_proof"));
        auto expect = fcc::pair_server_proof(reinterpret_cast<const uint8_t*>(pair_code.data()), pair_code.size(), "fidenne-pair-s1",
                                             exporter, observed_core_id, device_id);
        pair_code.assign(pair_code.size(), '\0');
        pair_code.clear();
        if (device_id.empty() || token.empty() || core_id != observed_core_id || !sp || sp->size() != 32 || !fcc::const_time_eq(expect.data(), sp->data(), 32))
            return fail("server_proof_invalid", FCC_ERR_PROTOCOL, 1000);
        push_paired(d, device_id, token, core_id);
        return FCC_OK;
    }
    static int64_t jint_or0(const json& j) { int64_t v = 0; jint(j, "id", v); return v; }

    // FCC_EV_PAIRED: the three fields to store, plus the v1.1 role when the Core sent one (§8.4).
    void push_paired(const json& d, const std::string& device_id, const std::string& token, const std::string& core_id) {
        json paired = {{"device_id", device_id}, {"token", token}, {"core_id", core_id}};
        const std::string role = jstr(d, "role");
        if (!role.empty() && role.size() <= 16) paired["role"] = role;
        std::string s = paired.dump(-1, ' ', false, json::error_handler_t::replace);
        push(FCC_EV_PAIRED, 0, &s);
    }

    void clear_pair_request() {
        pr = Pr::None;
        pr_request_id = pr_reveal_id = 0;
        pr_expires = 0;
        std::memset(pr_nonce, 0, sizeof pr_nonce);
        std::memset(pr_key, 0, sizeof pr_key);
        std::memset(pr_spki, 0, sizeof pr_spki);
        pr_sig.clear();
        pr_reveal_request.clear();
    }
    bool pairing_busy() const { return pair_id || pr != Pr::None; }
    bool approval_open() const { return pr != Pr::None; }   // pair.request sent, no final answer yet
    // "One request per connection" (§7.3) is read as one at the same time: after a refusal (denied, expired, busy, ...)
    // the same connection may send a new pair.request, with a new nonce. While one is open, nothing else is sent.

    // A refusal of pair.request or pair.reveal: the whole reply, and the device may ask again (§7.3).
    uint32_t pair_request_refused(const json& j, const std::string& raw) {
        clear_pair_request();
        push(FCC_EV_REPLY, jint_or0(j), &raw);
        return FCC_OK;
    }

    // pair.request answers accepted {request_id, core_nonce, expires_in_sec}: the SAS is fixed now, and pair.reveal goes out
    // at once (the Core drops an unrevealed request after 10 s).
    uint32_t on_pair_request_reply(const json& j, const std::string& raw, const std::string& result) {
        if (pr != Pr::Requested) return fail("bad_pair_request");
        if (result == "refused") return pair_request_refused(j, raw);
        static const json kEmpty = json::object();   // a reference, never a copy of the server's data
        const auto dit = j.find("data");
        const json& d = dit != j.end() ? *dit : kEmpty;
        const std::string request_id = jstr(d, "request_id");
        auto cn = fcc::base64url_decode(jstr(d, "core_nonce"));
        int64_t expires = 0;
        if (result != "accepted" || !fcc::is_id26(request_id) || !cn || cn->size() != 32 || !jint(d, "expires_in_sec", expires) ||
            expires <= 0 || expires > kMaxExpiresSec)
            return fail("bad_pair_request");
        const auto key = fcc::sas_key(exporter, observed_core_id, pr_spki, pr_nonce, cn->data());
        std::memcpy(pr_key, key.data(), 32);
        pr_expires = expires;
        int64_t id = 0;
        uint32_t r = request("pair.reveal", {{"request_id", request_id}, {"device_nonce", fcc::base64url(pr_nonce, 32)}, {"sig", pr_sig}}, id);
        if (r != FCC_OK) return fail("pair_reveal_status");
        std::memset(pr_nonce, 0, sizeof pr_nonce);
        pr_sig.clear();
        pr_reveal_id = id;
        pr_request_id = 0;
        pr = Pr::Revealed;
        pr_reveal_request = request_id;
        return FCC_OK;
    }

    // pair.reveal answers twice with its id: accepted {state:"pending"} (show the SAS now), then ok or a refusal.
    uint32_t on_pair_reveal_reply(const json& j, const std::string& raw, const std::string& result) {
        if (result == "refused") return pair_request_refused(j, raw);
        static const json kEmpty = json::object();
        const auto dit = j.find("data");
        const json& d = dit != j.end() ? *dit : kEmpty;
        if (pr == Pr::Revealed) {
            if (result != "accepted" || jstr(d, "state") != "pending") { clear_pair_request(); return fail("bad_pair_reveal"); }
            pr = Pr::Pending;
            char sas[7];
            fcc::sas_digits(pr_key, sas);
            std::string pending = json({{"request_id", pr_reveal_request}, {"sas", std::string(sas)}, {"expires_in_sec", pr_expires}}).dump();
            push(FCC_EV_PAIR_PENDING, 0, &pending);
            return FCC_OK;
        }
        if (pr != Pr::Pending || result != "ok") { clear_pair_request(); return fail("bad_pair_reveal"); }
        const std::string device_id = jstr(d, "device_id"), token = jstr(d, "token"), core_id = jstr(d, "core_id");
        auto sp = fcc::base64url_decode(jstr(d, "server_proof"));
        auto expect = fcc::pair_server_proof(pr_key, 32, "fidenne-pair-s2", exporter, observed_core_id, device_id);
        clear_pair_request();
        if (device_id.empty() || token.empty() || core_id != observed_core_id || !sp || sp->size() != 32 || !fcc::const_time_eq(expect.data(), sp->data(), 32))
            return fail("server_proof_invalid", FCC_ERR_PROTOCOL, 1000);
        push_paired(d, device_id, token, core_id);
        return FCC_OK;
    }

    // A server push (events.1, §6). Delivered only for a topic the Core confirmed as subscribed; a push of an unknown or
    // unsubscribed topic is dropped (forward compatible, and an app that never subscribes never sees one: not even a
    // topic-less frame ends such a session). For a subscribed topic, only a structurally broken frame ends the session
    // (seq missing or not rising, lost missing or negative, data not an object or without its topic's keys). Enum values
    // in events are open (§6): a push whose phase / change / reason / peer_class this build does not know is dropped and
    // counted (fcc_session_events_ignored), never fatal, so a later Core that adds a value does not cut old clients.
    uint32_t on_event(const json& j, const std::string& m) {
        const auto ti = j.find("topic");
        const bool has_topic = ti != j.end() && ti->is_string() && !ti->get_ref<const std::string&>().empty();
        if (!has_topic) return topics.empty() ? FCC_OK : fail("bad_event");
        const std::string topic = ti->get<std::string>();
        if (!topics.count(topic)) return FCC_OK;
        if (!event_frame_ok(j, topic)) return fail("bad_event");
        int64_t seq = 0;
        jint(j, "seq", seq);
        if (seq <= last_seq) return fail("bad_event");
        last_seq = seq;
        if (!event_values_known(j, topic)) { ++events_ignored; return FCC_OK; }
        push(FCC_EV_EVENT, 0, &m);
        return FCC_OK;
    }

    static bool in_list(const std::string& v, std::initializer_list<const char*> l) {
        for (const char* k : l) if (v == k) return true;
        return false;
    }
    static bool has_keys(const json& d, std::initializer_list<const char*> keys) {
        for (const char* k : keys) if (d.find(k) == d.end()) return false;
        return true;
    }
    static const json& event_data(const json& j) {
        static const json kEmpty = json::object();
        const auto dit = j.find("data");
        return dit != j.end() && dit->is_object() ? *dit : kEmpty;
    }
    static bool is_known_topic(const std::string& t) { return in_list(t, {"scan", "health", "devices", "pairing"}); }

    // The frame structure of §6 / tests/contract/events.json: seq >= 1, lost >= 0, data an object with the topic's keys.
    // Keys that depend on an enum value (pairing requested / dropped) are checked only for values this build knows.
    static bool event_frame_ok(const json& j, const std::string& topic) {
        int64_t seq = 0, lost = 0;
        if (!jint(j, "seq", seq) || seq < 1 || !jint(j, "lost", lost) || lost < 0) return false;
        const auto dit = j.find("data");
        if (dit == j.end() || !dit->is_object()) return false;
        const json& d = *dit;
        if (topic == "scan") return has_keys(d, {"root_id", "phase", "files_seen", "files_done", "errors", "percent"});
        if (topic == "health") return has_keys(d, {"warnings", "scanning", "roots_online", "roots_offline", "active_streams"});
        if (topic == "devices") return has_keys(d, {"change", "device_id"});
        if (topic == "pairing") {
            if (!has_keys(d, {"change"})) return false;
            const std::string change = jstr(d, "change");
            if (change == "requested") return has_keys(d, {"request_id", "name", "platform", "sas", "peer_class", "expires_in_sec"});
            if (change == "dropped") return has_keys(d, {"request_id", "reason"});
            if (in_list(change, {"approved", "denied", "expired", "withdrawn"})) return has_keys(d, {"request_id"});
        }
        return true;
    }

    // The enum values of v1.1 (open: an unknown one means "drop this push", see on_event).
    static bool event_values_known(const json& j, const std::string& topic) {
        const json& d = event_data(j);
        if (topic == "scan") return in_list(jstr(d, "phase"), {"detect", "walk", "parse", "index", "done", "failed", "cancelled"});
        if (topic == "health") return true;
        const std::string change = jstr(d, "change");
        if (topic == "devices") return in_list(change, {"paired", "renamed", "role_changed", "revoked", "online", "offline"});
        if (topic == "pairing") {
            if (!in_list(change, {"requested", "approved", "denied", "expired", "withdrawn", "dropped", "window_opened", "window_closed"}))
                return false;
            if (change == "requested") return in_list(jstr(d, "peer_class"), {"lan", "tailscale"});
            if (change == "dropped") return in_list(jstr(d, "reason"), {"reveal_timeout", "bad_reveal", "connection_closed"});
            return true;
        }
        return false;   // never reached: only known topics are kept as subscribed
    }

    // The boundary for server bytes: nothing thrown while parsing them leaves the session (a clean protocol failure instead).
    // nlohmann is built JSON_NOEXCEPTION, where a type error aborts rather than throws, so accessors above are type-checked;
    // this catches what remains (allocation failure, length errors).
    uint32_t parse_step(bool& progressed) {
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
        try {
            return st == St::WaitUpgrade ? parse_upgrade(progressed) : parse_frame(progressed);
        } catch (...) {
            progressed = false;
            try { in.clear(); msg.clear(); msg_op = -1; return fail("bad_message"); }
            catch (...) { st = St::Done; return FCC_ERR_PROTOCOL; }
        }
#else
        return st == St::WaitUpgrade ? parse_upgrade(progressed) : parse_frame(progressed);
#endif
    }

    uint32_t feed(const uint8_t* p, size_t n) {
        if (st == St::Done) return FCC_ERR_CLOSED;
        if (st == St::WaitTls) return FCC_ERR_STATE;
        in.append(reinterpret_cast<const char*>(p), n);
        for (;;) {
            if (st == St::Done) return q.empty() || q.back().type != FCC_EV_FAILED ? FCC_OK : FCC_ERR_PROTOCOL;
            bool progressed = false;
            uint32_t r = parse_step(progressed);
            if (r != FCC_OK) return r;
            if (!progressed) return FCC_OK;
        }
    }

    uint32_t request(const std::string& cmd, const json& args, int64_t& id) {
        if (kind != Kind::Control || st != St::Open || !ready) return FCC_ERR_STATE;
        id = next_id++;
        // Invalid UTF-8 from the app is replaced: the strict default would abort under JSON_NOEXCEPTION.
        std::string s = json({{"id", id}, {"cmd", cmd}, {"args", args}}).dump(-1, ' ', false, json::error_handler_t::replace);
        if (s.size() > kMaxText) return FCC_ERR_ARG;
        send_text(s);
        return FCC_OK;
    }
};

extern "C" {

fcc_session* fcc_control_new(const char* host, const char* expected_core_id) {
    if (!host || !*host) return nullptr;
    std::string pin = expected_core_id ? expected_core_id : "";
    if (!pin.empty() && !is_hex64(pin)) return nullptr;
    auto* s = new fcc_session{fcc_session::Kind::Control};
    s->host = host; s->expected_core_id = pin; s->path = "/control"; s->proto = "fidenne-core.1";
    return s;
}

fcc_session* fcc_stream_new(const char* host, const char* core_id, const char* ticket) {
    if (!host || !*host || !core_id || !is_hex64(core_id) || !ticket || !*ticket || std::strlen(ticket) > 256) return nullptr;
    auto* s = new fcc_session{fcc_session::Kind::Stream};
    s->host = host; s->expected_core_id = core_id; s->ticket = ticket; s->path = "/stream"; s->proto = "fidenne-stream.1";
    return s;
}

void fcc_session_free(fcc_session* s) { delete s; }

uint32_t fcc_session_tls_ready(fcc_session* s, const uint8_t peer_point65[65], const uint8_t exporter[32]) {
    if (!s || !peer_point65) return FCC_ERR_ARG;
    return s->tls_ready_point(peer_point65, exporter);
}

uint32_t fcc_session_tls_ready_spki(fcc_session* s, const uint8_t* spki_der, size_t spki_len, const uint8_t exporter[32]) {
    if (!s) return FCC_ERR_ARG;
    uint8_t point[65];
    if (!fcc::p256_from_spki(spki_der, spki_len, point)) { s->st = fcc_session::St::Done; return FCC_ERR_PIN; }
    return s->tls_ready_point(point, exporter);
}

uint32_t fcc_session_feed(fcc_session* s, const uint8_t* bytes, size_t len) {
    if (!s || (!bytes && len)) return FCC_ERR_ARG;
    return s->feed(bytes, len);
}

size_t fcc_session_output_size(const fcc_session* s) { return s ? s->out.size() : 0; }

size_t fcc_session_take_output(fcc_session* s, uint8_t* buf, size_t cap) {
    if (!s || !buf) return 0;
    size_t n = std::min(cap, s->out.size());
    std::memcpy(buf, s->out.data(), n);
    s->out.erase(0, n);
    return n;
}

int fcc_session_is_done(const fcc_session* s) { return !s || s->st == fcc_session::St::Done; }

int fcc_session_next_event(fcc_session* s, fcc_event* out) {
    if (!s || !out) return 0;
    std::memset(out, 0, sizeof *out);
    if (s->q.empty()) return 0;
    s->cur = std::move(s->q.front());
    s->q.pop_front();
    out->type = s->cur.type;
    out->request_id = s->cur.id;
    if (s->cur.has_json) { out->json = s->cur.json.c_str(); out->json_len = s->cur.json.size(); }
    if (s->cur.has_data) { out->data = reinterpret_cast<const uint8_t*>(s->cur.data.data()); out->data_len = s->cur.data.size(); }
    return 1;
}

const char* fcc_session_core_id(const fcc_session* s) { return s ? s->observed_core_id.c_str() : ""; }

uint32_t fcc_session_close(fcc_session* s) {
    if (!s) return FCC_ERR_ARG;
    if (s->st == fcc_session::St::Open) s->send_close(1000);
    s->st = fcc_session::St::Done;
    return FCC_OK;
}

uint32_t fcc_control_pair_ex(fcc_session* s, const char* code, const uint8_t device_pub_point65[65], const char* name, const char* platform) {
    if (!s || !code || !device_pub_point65) return FCC_ERR_ARG;
    // NULL or "" leaves the argument out; anything else must be valid whether or not it is sent (a bad value never depends on the Core).
    const std::string n = name ? name : "", p = platform ? platform : "";
    if ((!n.empty() && !fcc::name_ok(n)) || (!p.empty() && !fcc::platform_ok(p))) return FCC_ERR_ARG;
    if (s->kind != fcc_session::Kind::Control || s->st != fcc_session::St::Open || !s->ready || s->pairing_busy()) return FCC_ERR_STATE;
    char norm[13];
    if (fcc_normalize_pair_code(code, norm) != FCC_OK) return FCC_ERR_ARG;
    uint8_t spki[fcc::kSpkiLen];
    if (!fcc::spki_from_p256(device_pub_point65, spki)) return FCC_ERR_ARG;
    s->pair_code = norm;
    auto proof = fcc::pair_proof(s->pair_code, s->exporter, spki, sizeof spki);
    json args = {{"device_pub", fcc::base64url(spki, sizeof spki)}, {"proof", fcc::base64url(proof.data(), 32)}};
    // name and platform go out only to a Core that names admin.1 (PROTOCOL §7.2): a v1 Core refuses an unknown argument.
    if (s->features.count("admin.1")) {
        if (!n.empty()) args["name"] = n;
        if (!p.empty()) args["platform"] = p;
    }
    int64_t id = 0;
    uint32_t r = s->request("pair", args, id);
    if (r == FCC_OK) s->pair_id = id; else s->pair_code.clear();
    return r;
}

uint32_t fcc_control_pair(fcc_session* s, const char* code, const uint8_t device_pub_point65[65]) {
    return fcc_control_pair_ex(s, code, device_pub_point65, nullptr, nullptr);
}

int fcc_session_has_feature(const fcc_session* s, const char* feature) {
    return s && feature && s->ready && s->features.count(feature) ? 1 : 0;
}

int64_t fcc_reply_retry_after_sec(const char* reply_json) {
    if (!reply_json) return 0;
    return fcc::retry_after_sec(parse_server_json(reply_json));
}

uint32_t fcc_control_auth(fcc_session* s, const char* device_id, const char* token, fcc_sign_fn sign, void* ctx) {
    if (!s || !device_id || !*device_id || !token || !sign) return FCC_ERR_ARG;
    if (s->kind != fcc_session::Kind::Control || s->st != fcc_session::St::Open || !s->ready || s->auth_id || s->approval_open()) return FCC_ERR_STATE;
    Bytes m = bytes_of("fidenne-auth-v1");
    append(m, s->nonce.data(), s->nonce.size());
    append(m, s->exporter, 32);
    uint8_t der[80];
    size_t dl = sizeof der;
    if (sign(ctx, m.data(), m.size(), der, &dl) != 0 || dl == 0 || dl > sizeof der) return FCC_ERR_ARG;
    int64_t id = 0;
    uint32_t r = s->request("auth", {{"device_id", device_id}, {"token", token}, {"sig", fcc::base64url(der, dl)}}, id);
    if (r == FCC_OK) s->auth_id = id;
    return r;
}

// The v1.1 feature a command needs (§8.4, words.json "feature"): a v1.1 client sends it only when hello.features names it.
static const char* feature_of(const std::string& c) {
    if (c.rfind("events.", 0) == 0) return "events.1";
    if (c.rfind("admin.", 0) == 0 || c == "device.forget") return "admin.1";
    return nullptr;
}

uint32_t fcc_control_request(fcc_session* s, const char* cmd, const char* args_json, int64_t* request_id) {
    if (!s || !cmd || !*cmd || !request_id) return FCC_ERR_ARG;
    json args = args_json && *args_json ? json::parse(args_json, nullptr, false) : json::object();
    if (!args.is_object()) return FCC_ERR_ARG;
    std::string c = cmd;
    if (c == "pair" || c == "auth" || c == "pair.request" || c == "pair.reveal") return FCC_ERR_ARG;   // use the dedicated calls
    if (s->approval_open()) return FCC_ERR_STATE;   // the Core answers busy to anything sent while an approval is open (§7.3)
    const char* need = feature_of(c);
    if (need && s->ready && !s->features.count(need)) return FCC_ERR_UNSUPPORTED;
    const uint32_t r = s->request(c, args, *request_id);
    // Pushes are opt-in: once the Core confirms a subscription, its topics reach the app as FCC_EV_EVENT.
    if (r == FCC_OK && (c == "events.subscribe" || c == "events.unsubscribe")) s->topic_reqs.insert(*request_id);
    return r;
}

uint32_t fcc_control_pair_request(fcc_session* s, const uint8_t device_pub_point65[65], const uint8_t device_nonce[32], const char* name,
                                  const char* platform, fcc_sign_fn sign, void* ctx) {
    if (!s || !device_pub_point65 || !device_nonce || !name || !platform || !sign) return FCC_ERR_ARG;
    const std::string n = name, p = platform;
    if (!fcc::name_ok(n) || !fcc::platform_ok(p)) return FCC_ERR_ARG;
    if (s->kind != fcc_session::Kind::Control || s->st != fcc_session::St::Open || !s->ready || s->pairing_busy() || s->auth_id) return FCC_ERR_STATE;
    if (!s->features.count("pair.approve.1")) return FCC_ERR_UNSUPPORTED;
    // A fresh nonce every time: never all zero, never one this session already committed to.
    static const uint8_t kZero[32] = {0};
    if (fcc::const_time_eq(device_nonce, kZero, 32)) return FCC_ERR_ARG;
    const auto nh = fcc::sha256(device_nonce, 32);
    const std::string nonce_hash(reinterpret_cast<const char*>(nh.data()), nh.size());
    if (s->used_nonces.count(nonce_hash)) return FCC_ERR_ARG;
    uint8_t spki[fcc::kSpkiLen];
    if (!fcc::spki_from_p256(device_pub_point65, spki)) return FCC_ERR_ARG;
    // The reveal signature covers exporter, core_id and device_nonce only, so it is made now, while the caller's key is at hand.
    const Bytes m = fcc::request_sig_msg(s->exporter, s->observed_core_id, device_nonce);
    uint8_t der[80];
    size_t dl = sizeof der;
    if (sign(ctx, m.data(), m.size(), der, &dl) != 0 || dl == 0 || dl > sizeof der) return FCC_ERR_ARG;
    const auto commit = fcc::sas_commit(device_nonce);
    int64_t id = 0;
    uint32_t r = s->request("pair.request", {{"device_pub", fcc::base64url(spki, sizeof spki)}, {"commit", fcc::base64url(commit.data(), 32)},
                                             {"name", n}, {"platform", p}}, id);
    if (r != FCC_OK) return r;
    s->used_nonces.insert(nonce_hash);
    s->pr = fcc_session::Pr::Requested;
    s->pr_request_id = id;
    std::memcpy(s->pr_spki, spki, sizeof spki);
    std::memcpy(s->pr_nonce, device_nonce, 32);
    s->pr_sig = fcc::base64url(der, dl);
    return FCC_OK;
}

uint32_t fcc_pair_commit(const uint8_t device_nonce[32], uint8_t out[32]) {
    if (!device_nonce || !out) return FCC_ERR_ARG;
    const auto c = fcc::sas_commit(device_nonce);
    std::memcpy(out, c.data(), 32);
    return FCC_OK;
}

uint32_t fcc_pair_sas(const uint8_t exporter[32], const char* core_id_hex, const uint8_t device_spki_der[91], const uint8_t device_nonce[32],
                      const uint8_t core_nonce[32], uint8_t sas_key_out[32], char out[7]) {
    if (!exporter || !core_id_hex || !device_spki_der || !device_nonce || !core_nonce || !out || !is_hex64(core_id_hex)) return FCC_ERR_ARG;
    uint8_t point[65];
    if (!fcc::p256_from_spki(device_spki_der, fcc::kSpkiLen, point)) return FCC_ERR_ARG;
    const auto key = fcc::sas_key(exporter, core_id_hex, device_spki_der, device_nonce, core_nonce);
    fcc::sas_digits(key.data(), out);
    if (sas_key_out) std::memcpy(sas_key_out, key.data(), 32);
    return FCC_OK;
}

uint32_t fcc_abi_version(void) { return FCC_ABI_VERSION; }

uint64_t fcc_session_events_ignored(const fcc_session* s) { return s ? s->events_ignored : 0; }

uint32_t fcc_core_id_from_p256(const uint8_t point65[65], char out_hex[65]) {
    uint8_t spki[fcc::kSpkiLen];
    if (!point65 || !out_hex || !fcc::spki_from_p256(point65, spki)) return FCC_ERR_ARG;
    auto d = fcc::sha256(spki, sizeof spki);
    std::string h = fcc::to_hex(d.data(), 32);
    std::memcpy(out_hex, h.c_str(), 65);
    return FCC_OK;
}

uint32_t fcc_spki_from_p256(const uint8_t point65[65], uint8_t out_der[91]) {
    if (!point65 || !out_der || !fcc::spki_from_p256(point65, out_der)) return FCC_ERR_ARG;
    return FCC_OK;
}

uint32_t fcc_normalize_pair_code(const char* in, char out[13]) {
    if (!in || !out) return FCC_ERR_ARG;
    std::string o;
    for (const char* p = in; *p; ++p) {
        char c = *p;
        if (c == '-' || c == ' ') continue;
        if (c >= 'a' && c <= 'z') c = char(c - 32);
        if (c == 'I' || c == 'L') c = '1';
        if (c == 'O') c = '0';
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z')) || c == 'U') return FCC_ERR_ARG;
        o += c;
        if (o.size() > 12) return FCC_ERR_ARG;
    }
    if (o.size() != 12) return FCC_ERR_ARG;
    std::memcpy(out, o.c_str(), 13);
    return FCC_OK;
}

} // extern "C"
