// SPDX-License-Identifier: Apache-2.0
#include "client.hpp"
#include "common/util.hpp"

#include <opusfile.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <thread>
#include <openssl/crypto.h>

namespace fidenne::client {

namespace {

std::string jstr(const json& j, const char* k) {
    if (!j.is_object() || !j.contains(k) || !j[k].is_string()) return {};
    return j[k].get<std::string>();
}

bool has_feature(const json& hello, const char* name) {
    if (!hello.is_object() || !hello.contains("features") || !hello["features"].is_array()) return false;
    for (const auto& x : hello["features"])
        if (x.is_string() && x.get<std::string>() == name) return true;
    return false;
}

void wipe_bytes(Bytes& b) {
    if (!b.empty()) {
        OPENSSL_cleanse(b.data(), b.size());
        b.clear();
    }
}

void wipe_string(std::string& s) {
    if (!s.empty()) {
        OPENSSL_cleanse(s.data(), s.size());
        s.clear();
    }
}

} // namespace

double mono_ms_now() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool State::load(const std::string& path) {
    auto b = read_file_bounded(path, 1 << 20);
    if (!b) return false;
    json j = json::parse(std::string(b->begin(), b->end()), nullptr, false);
    if (!j.is_object()) return false;
    core_id = j.value("core_id", "");
    host = j.value("host", "");
    port = j.value("port", 0);
    device_id = j.value("device_id", "");
    token = j.value("token", "");
    device_key_pem = j.value("device_key_pem", "");
    return !core_id.empty() && !device_key_pem.empty();
}

bool State::save(const std::string& path) const {
    json j = {{"core_id", core_id}, {"host", host}, {"port", port}, {"device_id", device_id}, {"token", token}, {"device_key_pem", device_key_pem}};
    std::string s = j.dump(2);
    return write_file_atomic(path, reinterpret_cast<const uint8_t*>(s.data()), s.size(), 0600);
}

std::string normalize_pair_code(const std::string& in) {
    std::string out;
    for (char c : in) {
        if (c == '-' || c == ' ') continue;
        if (c >= 'a' && c <= 'z') c = char(c - 32);
        if (c == 'I' || c == 'L') c = '1';
        if (c == 'O') c = '0';
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z')) || c == 'U') return "";
        out += c;
    }
    return out.size() == 12 ? out : "";
}

Control::~Control() { close(); }

void Control::close() {
    if (ws_) ws_->send_close(1000);
    ws_.reset();
    conn_.reset();
}

static std::unique_ptr<TlsConn> open_pinned(TlsClient& tls, const std::string& host, int port, const std::string& expect,
                                            std::string& observed, std::string& err) {
    if (!tls.init()) { err = "tls_init"; return nullptr; }
    auto c = tls.connect(host, port, 5000, err);
    if (!c) return nullptr;
    observed = spki_fingerprint_hex(c->peer_spki());
    if (!expect.empty() && observed != expect) { err = "core_id_mismatch"; return nullptr; }
    c->set_timeouts(30000, 30000);
    return c;
}

bool Control::connect(const std::string& host, int port, const std::string& expected_core_id, std::string& err) {
    conn_ = open_pinned(tls_, host, port, expected_core_id, observed_core_id_, err);
    if (!conn_) return false;
    if (!WsConn::client_handshake(*conn_, host, "/control", "fidenne-core.1")) { err = "ws_handshake"; return false; }
    ws_ = std::make_unique<WsConn>(*conn_, false);
    std::string m;
    if (ws_->recv(m, 64 * 1024) != WsConn::Op::Text) { err = "no_hello"; return false; }
    hello_ = json::parse(m, nullptr, false);
    if (!hello_.is_object() || hello_.value("type", "") != "hello" || hello_.value("core_id", "") != observed_core_id_) { err = "bad_hello"; return false; }
    return true;
}

json Control::raw(const std::string& text) {
    if (!ws_ || !ws_->send_text(text)) return json{{"result", "transport_error"}};
    std::string m;
    auto op = ws_->recv(m, 4 << 20);
    if (op != WsConn::Op::Text) return json{{"result", "transport_error"}, {"op", int(op)}};
    json r = json::parse(m, nullptr, false);
    return r.is_discarded() ? json{{"result", "transport_error"}} : r;
}

json Control::call(const std::string& cmd, const json& args, std::string* binary_out) {
    json req = {{"id", next_id_++}, {"cmd", cmd}, {"args", args}};
    json r = raw(req.dump());
    if (binary_out && r.value("result", "") == "ok" && r.contains("data") && r["data"].contains("bytes")) {
        std::string b;
        if (ws_->recv(b, 4 << 20) == WsConn::Op::Binary) *binary_out = std::move(b);
    }
    return r;
}

bool Control::pair(const std::string& code_in, State& st, std::string& err) {
    std::string code = normalize_pair_code(code_in);
    if (code.empty()) { err = "bad_code_format"; return false; }
    auto exporter = conn_->exporter();
    if (!exporter) { err = "no_exporter"; return false; }
    EVP_PKEY* key = p256_generate();
    Bytes pub = pkey_spki_der(key);
    std::string pem = pkey_to_pem(key);
    pkey_free(key);
    Bytes kb(code.begin(), code.end());
    std::string l1 = "fidenne-pair-c1";
    Bytes msg(l1.begin(), l1.end());
    msg.insert(msg.end(), exporter->begin(), exporter->end());
    msg.insert(msg.end(), pub.begin(), pub.end());
    Bytes proof = hmac_sha256(kb, msg.data(), msg.size());
    json r = call("pair", {{"device_pub", base64url(pub.data(), pub.size())}, {"proof", base64url(proof.data(), proof.size())}});
    if (r.value("result", "") != "ok") { err = r.value("code", r.value("result", "error")); return false; }
    auto& d = r["data"];
    std::string device_id = d.value("device_id", "");
    std::string l2 = "fidenne-pair-s1";
    Bytes smsg(l2.begin(), l2.end());
    smsg.insert(smsg.end(), exporter->begin(), exporter->end());
    smsg.insert(smsg.end(), observed_core_id_.begin(), observed_core_id_.end());
    smsg.insert(smsg.end(), device_id.begin(), device_id.end());
    Bytes expect = hmac_sha256(kb, smsg.data(), smsg.size());
    auto sp = base64url_decode(d.value("server_proof", ""));
    if (!sp || sp->size() != 32 || !const_time_eq(expect.data(), sp->data(), 32) || d.value("core_id", "") != observed_core_id_) {
        err = "server_proof_invalid";
        return false;
    }
    st.core_id = observed_core_id_;
    st.device_id = device_id;
    st.token = d.value("token", "");
    st.device_key_pem = pem;
    return true;
}

bool Control::pair_request(const std::string& name, const std::string& platform, State& st,
                           std::string& sas_out, std::string& code) {
    (void)st;   // filled by pair_wait once the owner approves
    code.clear();
    sas_out.clear();
    last_role_.clear();
    wipe_bytes(pair_sas_key_);
    wipe_string(pair_pem_);
    pair_pending_ = false;
    reveal_id_ = 0;
    if (!conn_ || !ws_) { code = "not_connected"; return false; }
    if (!has_feature(hello_, "pair.approve.1")) { code = "pair_approve_unsupported"; return false; }
    auto exporter = conn_->exporter();
    if (!exporter || exporter->size() != 32) { code = "no_exporter"; return false; }

    EVP_PKEY* key = p256_generate();
    if (!key) { code = "keygen_failed"; return false; }
    Bytes pub = pkey_spki_der(key);
    if (pub.size() != 91) { pkey_free(key); code = "bad_device_pub"; return false; }
    std::string pem = pkey_to_pem(key);
    if (pem.empty()) { pkey_free(key); code = "keygen_failed"; return false; }

    // commit = SHA-256("fidenne-sas-c1" || device_nonce)
    Bytes device_nonce = random_bytes(32);
    static const char kCommitLabel[] = "fidenne-sas-c1";
    Bytes cmsg(kCommitLabel, kCommitLabel + sizeof(kCommitLabel) - 1);
    cmsg.insert(cmsg.end(), device_nonce.begin(), device_nonce.end());
    Bytes commit = sha256(cmsg.data(), cmsg.size());

    json req = {{"id", next_id_++}, {"cmd", "pair.request"},
                {"args", {{"device_pub", base64url(pub.data(), pub.size())}, {"name", name},
                          {"platform", platform}, {"commit", base64url(commit.data(), commit.size())}}}};
    json r = raw(req.dump());
    if (jstr(r, "result") != "accepted") {
        pkey_free(key);
        code = jstr(r, "code");
        if (code.empty()) code = jstr(r, "result");
        if (code.empty()) code = "pair_request_failed";
        return false;
    }
    if (!r.contains("data") || !r["data"].is_object()) {
        pkey_free(key);
        code = "bad_reply";
        return false;
    }
    const json& d = r["data"];
    std::string request_id = jstr(d, "request_id");
    auto core_nonce = base64url_decode(jstr(d, "core_nonce"));
    if (request_id.empty() || !core_nonce || core_nonce->size() != 32) {
        pkey_free(key);
        code = "bad_reply";
        return false;
    }

    // sas_key = HMAC-SHA256(exporter, "fidenne-sas-v1" || core_id || device_pub || device_nonce || core_nonce)
    static const char kSasLabel[] = "fidenne-sas-v1";
    Bytes smsg(kSasLabel, kSasLabel + sizeof(kSasLabel) - 1);
    smsg.insert(smsg.end(), observed_core_id_.begin(), observed_core_id_.end());
    smsg.insert(smsg.end(), pub.begin(), pub.end());
    smsg.insert(smsg.end(), device_nonce.begin(), device_nonce.end());
    smsg.insert(smsg.end(), core_nonce->begin(), core_nonce->end());
    Bytes sas_key = hmac_sha256(*exporter, smsg.data(), smsg.size());
    uint64_t v = 0;
    for (size_t i = 0; i < 8; ++i) v = (v << 8) | (i < sas_key.size() ? uint64_t(sas_key[i]) : uint64_t(0));
    char sas_buf[8];
    std::snprintf(sas_buf, sizeof sas_buf, "%06u", unsigned(v % 1000000ULL));
    sas_out = sas_buf;

    // sig = ECDSA-P256-SHA256(device_key, "fidenne-pair-r1" || exporter || core_id || device_nonce)
    static const char kRevealLabel[] = "fidenne-pair-r1";
    Bytes rmsg(kRevealLabel, kRevealLabel + sizeof(kRevealLabel) - 1);
    rmsg.insert(rmsg.end(), exporter->begin(), exporter->end());
    rmsg.insert(rmsg.end(), observed_core_id_.begin(), observed_core_id_.end());
    rmsg.insert(rmsg.end(), device_nonce.begin(), device_nonce.end());
    Bytes sig = ecdsa_sign_sha256(key, rmsg);
    pkey_free(key);
    if (sig.empty()) {
        wipe_bytes(sas_key);
        code = "sign_failed";
        return false;
    }

    int64_t rid = next_id_++;
    json reveal_req = {{"id", rid}, {"cmd", "pair.reveal"},
                       {"args", {{"request_id", request_id},
                                 {"device_nonce", base64url(device_nonce.data(), device_nonce.size())},
                                 {"sig", base64url(sig.data(), sig.size())}}}};
    json rv = raw(reveal_req.dump());
    bool pending = jstr(rv, "result") == "accepted" && rv.contains("data") && rv["data"].is_object() &&
                   jstr(rv["data"], "state") == "pending";
    if (!pending) {
        wipe_bytes(sas_key);
        code = jstr(rv, "code");
        if (code.empty()) code = jstr(rv, "result");
        if (code.empty()) code = "reveal_failed";
        return false;
    }

    pair_pem_ = std::move(pem);
    pair_sas_key_ = std::move(sas_key);
    reveal_id_ = rid;
    pair_pending_ = true;
    return true;
}

bool Control::pair_wait(State& st, std::string& code) {
    code.clear();
    if (!pair_pending_ || !conn_ || !ws_ || pair_sas_key_.size() != 32) {
        code = "no_pair_request";
        return false;
    }
    auto fail = [&](const std::string& c) {
        code = c;
        wipe_bytes(pair_sas_key_);
        wipe_string(pair_pem_);
        pair_pending_ = false;
        reveal_id_ = 0;
        return false;
    };
    const int64_t deadline = mono_ms() + 135000;   // request expiry (120 s) plus margin
    for (;;) {
        int64_t left = deadline - mono_ms();
        if (left <= 0) return fail("timeout");
        if (!conn_->wait_readable(int(std::min<int64_t>(left, 1000)))) {
            if (conn_->aborted()) return fail("transport_error");
            if (mono_ms() >= deadline) return fail("timeout");
            continue;
        }
        std::string m;
        auto op = ws_->recv(m, 4 << 20);
        if (op == WsConn::Op::Timeout) continue;
        if (op != WsConn::Op::Text) return fail(op == WsConn::Op::Close ? "closed" : "transport_error");
        json r = json::parse(m, nullptr, false);
        if (r.is_discarded() || !r.is_object()) return fail("bad_reply");
        if (jstr(r, "type") == "event") continue;
        if (r.contains("id") && r["id"].is_number_integer() && r["id"].get<int64_t>() != reveal_id_)
            return fail("unexpected_reply");
        std::string result = jstr(r, "result");
        if (result == "accepted") continue;
        if (result != "ok") {
            std::string c = jstr(r, "code");
            if (c.empty()) c = result.empty() ? "refused" : result;
            return fail(c);
        }
        if (!r.contains("data") || !r["data"].is_object()) return fail("bad_reply");
        const json& d = r["data"];
        std::string device_id = jstr(d, "device_id");
        std::string core_id = jstr(d, "core_id");
        std::string token = jstr(d, "token");
        auto sp = base64url_decode(jstr(d, "server_proof"));
        auto exporter = conn_->exporter();
        if (device_id.empty() || token.empty() || !sp || sp->size() != 32 || !exporter || exporter->size() != 32 ||
            core_id != observed_core_id_)
            return fail("server_proof_invalid");
        static const char kProofLabel[] = "fidenne-pair-s2";
        Bytes pmsg(kProofLabel, kProofLabel + sizeof(kProofLabel) - 1);
        pmsg.insert(pmsg.end(), exporter->begin(), exporter->end());
        pmsg.insert(pmsg.end(), observed_core_id_.begin(), observed_core_id_.end());
        pmsg.insert(pmsg.end(), device_id.begin(), device_id.end());
        Bytes expect = hmac_sha256(pair_sas_key_, pmsg.data(), pmsg.size());
        if (!const_time_eq(expect.data(), sp->data(), 32)) return fail("server_proof_invalid");
        st.core_id = observed_core_id_;
        st.device_id = device_id;
        st.token = token;
        st.device_key_pem = pair_pem_;
        last_role_ = jstr(d, "role");
        wipe_bytes(pair_sas_key_);
        wipe_string(pair_pem_);
        pair_pending_ = false;
        reveal_id_ = 0;
        return true;
    }
}

std::optional<json> Control::next_event(int timeout_ms) {
    if (!conn_ || !ws_) return json{{"error", "not_connected"}};
    const int64_t deadline = mono_ms_now() + (timeout_ms > 0 ? int64_t(timeout_ms) : 0);
    for (;;) {
        int64_t left = deadline - mono_ms_now();
        int wait_ms;
        if (left <= 0) {
            if (!conn_->wait_readable(0)) return std::nullopt;
            wait_ms = 0;
        } else {
            wait_ms = int(std::min<int64_t>(left, 1000));
        }
        if (!conn_->wait_readable(wait_ms)) {
            if (conn_->aborted()) return json{{"error", "transport_error"}};
            if (mono_ms_now() >= deadline) return std::nullopt;
            continue;
        }
        std::string m;
        auto op = ws_->recv(m, 4 << 20);
        if (op == WsConn::Op::Timeout) {
            if (mono_ms_now() >= deadline) return std::nullopt;
            continue;
        }
        if (op != WsConn::Op::Text)
            return json{{"error", op == WsConn::Op::Close ? "closed" : "transport_error"}};
        json j = json::parse(m, nullptr, false);
        if (j.is_discarded() || !j.is_object()) return json{{"error", "bad_message"}};
        if (jstr(j, "type") == "event") return j;
        return json{{"error", "unexpected_reply"}, {"reply", j}};
    }
}

bool Control::auth(const State& st, std::string& err) {
    auto exporter = conn_->exporter();
    auto nonce = base64url_decode(hello_.value("nonce", ""));
    if (!exporter || !nonce || nonce->size() != 32) { err = "bad_hello"; return false; }
    EVP_PKEY* key = pkey_from_pem(st.device_key_pem);
    if (!key) { err = "bad_state"; return false; }
    std::string l = "fidenne-auth-v1";
    Bytes msg(l.begin(), l.end());
    msg.insert(msg.end(), nonce->begin(), nonce->end());
    msg.insert(msg.end(), exporter->begin(), exporter->end());
    Bytes sig = ecdsa_sign_sha256(key, msg);
    pkey_free(key);
    json r = call("auth", {{"device_id", st.device_id}, {"token", st.token}, {"sig", base64url(sig.data(), sig.size())}});
    if (r.value("result", "") != "ok") { err = r.value("code", r.value("result", "error")); return false; }
    return true;
}

bool fetch_stream(const std::string& host, int port, const std::string& core_id, const std::string& ticket,
                  const std::function<bool(const uint8_t*, size_t)>& sink, StreamResult& out, std::string& err,
                  int per_chunk_delay_ms) {
    TlsClient tls;
    std::string observed;
    auto c = open_pinned(tls, host, port, core_id, observed, err);
    if (!c) return false;
    if (!WsConn::client_handshake(*c, host, "/stream", "fidenne-stream.1")) { err = "ws_handshake"; return false; }
    WsConn ws(*c, false);
    if (!ws.send_text(json{{"ticket", ticket}}.dump())) { err = "send"; return false; }
    for (;;) {
        std::string m;
        auto op = ws.recv(m, 1 << 20);
        if (op == WsConn::Op::Text) {
            json j = json::parse(m, nullptr, false);
            std::string t = j.is_object() ? j.value("type", "") : "";
            if (t == "stream.start") out.start = j;
            else if (t == "stream.end") { out.end = j; out.ended_at_ms = mono_ms_now(); ws.send_close(1000); return true; }
        } else if (op == WsConn::Op::Binary) {
            if (out.first_byte_at_ms == 0) out.first_byte_at_ms = mono_ms_now();
            out.received += int64_t(m.size());
            if (!sink(reinterpret_cast<const uint8_t*>(m.data()), m.size())) { ws.send_close(1000); err = "sink"; return false; }
            if (per_chunk_delay_ms) std::this_thread::sleep_for(std::chrono::milliseconds(per_chunk_delay_ms));
        } else {
            out.ended_at_ms = mono_ms_now();
            err = op == WsConn::Op::Close ? "closed_without_end" : "transport_closed";
            return false;
        }
    }
}

bool opus_decode_info(const std::string& data, double& seconds, int& channels, int64_t& samples48k) {
    int e = 0;
    OggOpusFile* of = op_open_memory(reinterpret_cast<const unsigned char*>(data.data()), data.size(), &e);
    if (!of) return false;
    channels = op_channel_count(of, -1);
    std::vector<float> buf(5760 * 2);
    samples48k = 0;
    for (;;) {
        int n = op_read_float_stereo(of, buf.data(), int(buf.size()));
        if (n < 0) { op_free(of); return false; }
        if (n == 0) break;
        samples48k += n;
    }
    op_free(of);
    seconds = double(samples48k) / 48000.0;
    return true;
}

} // namespace fidenne::client
