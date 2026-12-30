// SPDX-License-Identifier: Apache-2.0
// fcc-tool: drives the shared client library (fidenne_core_client + the
// OpenSSL transport) against a real fidenne-cored. Used by the e2e test and
// as a worked example for the app adapters. One JSON object per line on stdout.
#include "fidenne_core_client.h"
#include "../adapters/openssl/fcc_openssl.hpp"

#include "json.hpp"
#include <openssl/evp.h>

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <thread>
#include <vector>

using json = nlohmann::json;
using fcc_openssl::Connection;
using fcc_openssl::DeviceKey;

namespace {

void out(const json& j) { std::printf("%s\n", j.dump().c_str()); std::fflush(stdout); }

int usage() {
    std::fprintf(stderr,
        "usage: fcc-tool --state <file> <command> ...\n"
        "  pair <host> <port> <code> [--core-id <hex>]\n"
        "  call <cmd> <json-args>                 raw reply\n"
        "  artwork <hash> <size> <out>\n"
        "  play <track_id> <tier> [--start-ms N] [--platform P]  stream + decode, prints PCM summary\n"
        "  sync                                   albums -> album_tracks walk\n"
        "  decode-file <codec> <path> [--skip-to-byte N --header-bytes H --end-byte E]  local reference decode\n");
    return 64;
}

struct State {
    std::string host, core_id, device_id, token, key_pem;
    int port = 0;
    bool load(const std::string& p) {
        std::ifstream f(p);
        if (!f) return false;
        json j = json::parse(f, nullptr, false);
        if (!j.is_object()) return false;
        host = j.value("host", ""); port = j.value("port", 0); core_id = j.value("core_id", "");
        device_id = j.value("device_id", ""); token = j.value("token", ""); key_pem = j.value("device_key_pem", "");
        return !host.empty() && port > 0 && core_id.size() == 64;
    }
    bool save(const std::string& p) const {
        std::ofstream f(p);
        f << json{{"host", host}, {"port", port}, {"core_id", core_id}, {"device_id", device_id}, {"token", token}, {"device_key_pem", key_pem}}.dump(2);
        return bool(f);
    }
};

// PCM summary: frames, format and a SHA-256 over the float32 samples.
struct PcmSum {
    EVP_MD_CTX* md = EVP_MD_CTX_new();
    uint64_t frames = 0;
    PcmSum() { EVP_DigestInit_ex(md, EVP_sha256(), nullptr); }
    ~PcmSum() { EVP_MD_CTX_free(md); }
    void add(const float* p, size_t n_frames, uint32_t ch) { EVP_DigestUpdate(md, p, n_frames * ch * sizeof(float)); frames += n_frames; }
    std::string hex() {
        unsigned char h[32]; unsigned l = 0;
        EVP_DigestFinal_ex(md, h, &l);
        static const char* d = "0123456789abcdef";
        std::string s;
        for (unsigned i = 0; i < l; ++i) { s += d[h[i] >> 4]; s += d[h[i] & 15]; }
        return s;
    }
};

// Feeds bytes to a decoder, draining PCM as it goes (the app pushes the PCM
// to the engine at this point instead of hashing it).
struct Decode {
    fcc_decoder* d = nullptr;
    PcmSum sum;
    std::vector<float> buf;
    uint32_t err = FCC_OK;
    bool ended = false;
    explicit Decode(const char* codec) { d = fcc_decoder_new(codec, 0); }
    ~Decode() { if (d) fcc_decoder_free(d); }
    void drain() {
        buf.resize(4096 * 8);   // up to 8 channels; read also reports the end status before any format exists
        for (;;) {
            fcc_pcm_format f{};
            fcc_decoder_format(d, &f);
            uint32_t got = 0;
            uint32_t r = fcc_decoder_read_f32(d, buf.data(), 4096, &got);
            if (got && f.channels == 0) fcc_decoder_format(d, &f);
            if (got) sum.add(buf.data(), got, f.channels);
            if (r == FCC_AGAIN && got == 0) return;
            if (r == FCC_ERR_CLOSED) { ended = true; return; }
            if (r == FCC_ERR_DECODE) { err = r; ended = true; return; }
        }
    }
    void write(const uint8_t* p, size_t n) {
        size_t off = 0;
        while (off < n && !ended) {
            size_t taken = 0;
            fcc_decoder_write(d, p + off, n - off, &taken);
            off += taken;
            drain();
            if (taken == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    void finish() {
        fcc_decoder_end_input(d);
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (!ended && std::chrono::steady_clock::now() < deadline) { drain(); if (!ended) std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
    }
    json summary() {
        fcc_pcm_format f{};
        fcc_decoder_format(d, &f);
        return {{"rate_hz", f.rate_hz}, {"channels", f.channels}, {"bits", f.bits}, {"frames", sum.frames}, {"pcm_sha256", sum.hex()},
                {"decode_error", err == FCC_ERR_DECODE}};
    }
};

struct Control {
    Connection conn;
    fcc_session* s = nullptr;
    json hello;
    ~Control() { conn.close(); if (s) fcc_session_free(s); }
    bool open(const std::string& host, int port, const std::string& pin, std::string& err) {
        s = fcc_control_new(host.c_str(), pin.empty() ? nullptr : pin.c_str());
        if (!conn.open(host, port, s, 5000, err)) return false;
        bool ready = conn.run_until([&](const fcc_event& e) {
            if (e.type == FCC_EV_READY) { hello = json::parse(e.json, nullptr, false); return true; }
            if (e.type == FCC_EV_FAILED) { err = json::parse(e.json, nullptr, false).value("code", "failed"); return true; }
            return false;
        }, 5000);
        if (!ready && err.empty()) err = "timeout";
        return ready && err.empty();
    }
    // Waits for one event type (or REPLY with id); returns its JSON.
    json wait(uint32_t type, int64_t id, const uint8_t** data = nullptr, size_t* dlen = nullptr, std::vector<uint8_t>* keep = nullptr) {
        json r = {{"error", "timeout"}};
        conn.run_until([&](const fcc_event& e) {
            if (e.type == FCC_EV_FAILED || e.type == FCC_EV_CLOSED) { r = {{"error", e.type == FCC_EV_FAILED ? json::parse(e.json, nullptr, false).value("code", "failed") : "closed"}}; return true; }
            if (e.type == FCC_EV_REPLY && (type == FCC_EV_REPLY ? e.request_id == id : true)) {
                r = json::parse(e.json, nullptr, false);
                if (keep && e.data) keep->assign(e.data, e.data + e.data_len);
                return true;
            }
            if (e.type == type) { r = json::parse(e.json, nullptr, false); r["__event"] = int(type); return true; }
            return false;
        }, 15000);
        (void)data; (void)dlen;
        return r;
    }
    json call(const std::string& cmd, const json& args, std::vector<uint8_t>* bin = nullptr) {
        int64_t id = 0;
        uint32_t st = fcc_control_request(s, cmd.c_str(), args.dump().c_str(), &id);
        if (st != FCC_OK) return {{"error", "request_status"}, {"status", st}};
        return wait(FCC_EV_REPLY, id, nullptr, nullptr, bin);
    }
};

bool connect_auth(Control& c, State& st, DeviceKey& key) {
    std::string err;
    if (!key.from_pem(st.key_pem)) { out({{"error", "bad_key"}}); return false; }
    if (!c.open(st.host, st.port, st.core_id, err)) { out({{"error", err}}); return false; }
    if (fcc_control_auth(c.s, st.device_id.c_str(), st.token.c_str(), &DeviceKey::sign, &key) != FCC_OK) { out({{"error", "auth_status"}}); return false; }
    json r = c.wait(FCC_EV_AUTHED, -1);
    if (!r.contains("__event")) { out({{"error", "auth"}, {"reply", r}}); return false; }
    return true;
}

std::vector<uint8_t> read_file(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

} // namespace

int main(int argc, char** argv) {
#ifndef _WIN32
    std::signal(SIGPIPE, SIG_IGN);
#endif
    if (argc >= 2 && std::strcmp(argv[1], "decode-file") == 0) {
        // decode-file <codec> <path> [--skip-to-byte N --header-bytes H]
        if (argc < 4) return usage();
        std::vector<std::string> a(argv + 2, argv + argc);
        long long skip = 0, hdr = 0, endb = 0;
        for (size_t i = 0; i + 1 < a.size(); ++i) {
            if (a[i] == "--skip-to-byte") skip = std::atoll(a[i + 1].c_str());
            if (a[i] == "--header-bytes") hdr = std::atoll(a[i + 1].c_str());
            if (a[i] == "--end-byte") endb = std::atoll(a[i + 1].c_str());
        }
        auto bytes = read_file(a[1]);
        if (endb > 0 && size_t(endb) < bytes.size()) bytes.resize(size_t(endb));
        Decode dec(a[0].c_str());
        if (!dec.d) { out({{"error", "unsupported_codec"}}); return 1; }
        if (skip > 0) {
            dec.write(bytes.data(), size_t(hdr));
            dec.write(bytes.data() + skip, bytes.size() - size_t(skip));
        } else dec.write(bytes.data(), bytes.size());
        dec.finish();
        out(dec.summary());
        return 0;
    }
    if (argc < 4 || std::strcmp(argv[1], "--state") != 0) return usage();
    std::string state_path = argv[2], cmd = argv[3];
    std::vector<std::string> a(argv + 4, argv + argc);
    auto opt = [&](const std::string& n, const std::string& def) { for (size_t i = 0; i + 1 < a.size(); ++i) if (a[i] == n) return a[i + 1]; return def; };

    if (cmd == "pair") {
        if (a.size() < 3) return usage();
        State st;
        st.host = a[0]; st.port = std::atoi(a[1].c_str());
        DeviceKey key;
        key.generate();
        uint8_t pt[65];
        key.point(pt);
        Control c;
        std::string err;
        if (!c.open(st.host, st.port, opt("--core-id", ""), err)) { out({{"paired", false}, {"code", err}}); return 1; }
        uint32_t ps = fcc_control_pair(c.s, a[2].c_str(), pt);
        if (ps != FCC_OK) { out({{"paired", false}, {"code", "bad_code_format"}, {"status", ps}}); return 1; }
        json r = c.wait(FCC_EV_PAIRED, -1);
        if (!r.contains("__event")) { out({{"paired", false}, {"code", r.value("code", r.value("error", "refused"))}}); return 1; }
        st.core_id = r.value("core_id", ""); st.device_id = r.value("device_id", ""); st.token = r.value("token", ""); st.key_pem = key.to_pem();
        if (!st.save(state_path)) { out({{"error", "save_state"}}); return 1; }
        out({{"paired", true}, {"device_id", st.device_id}, {"core_id", st.core_id}});
        return 0;
    }

    State st;
    if (!st.load(state_path)) { out({{"error", "no_state"}}); return 1; }
    DeviceKey key;
    Control c;
    if (!connect_auth(c, st, key)) return 1;

    if (cmd == "call") {
        if (a.size() < 2) return usage();
        out(c.call(a[0], json::parse(a[1], nullptr, false)));
        return 0;
    }
    if (cmd == "artwork") {
        if (a.size() < 3) return usage();
        std::vector<uint8_t> bin;
        json r = c.call("library.artwork", {{"artwork_hash", a[0]}, {"size", a[1]}}, &bin);
        if (r.value("result", "") == "ok") { std::ofstream f(a[2], std::ios::binary); f.write(reinterpret_cast<const char*>(bin.data()), std::streamsize(bin.size())); }
        out({{"result", r.value("result", r.value("error", ""))}, {"bytes", bin.size()}, {"declared", r.contains("data") ? r["data"].value("bytes", -1) : -1}});
        return 0;
    }
    if (cmd == "sync") {
        // Same walk the app's collection feed does: every album, then its tracks.
        auto t0 = std::chrono::steady_clock::now();
        size_t albums = 0, tracks = 0, calls = 0;
        auto pace = [&] { ++calls; std::this_thread::sleep_for(std::chrono::milliseconds(70)); };   // < 15 req/s under the 20 req/s limit
        std::string cursor;
        std::vector<std::string> ids;
        do {
            json args = {{"section", "albums"}, {"limit", 100}};
            if (!cursor.empty()) args["cursor"] = cursor;
            json r = c.call("library.browse", args); pace();
            if (r.value("result", "") != "ok") { out({{"error", "browse"}, {"reply", r}}); return 1; }
            for (auto& it : r["data"]["items"]) ids.push_back(it.value("album_id", ""));
            cursor = r["data"].value("next_cursor", json()).is_string() ? r["data"]["next_cursor"].get<std::string>() : "";
        } while (!cursor.empty());
        for (auto& id : ids) {
            ++albums;
            std::string cur;
            do {
                json args = {{"section", "album_tracks"}, {"id", id}, {"limit", 100}};
                if (!cur.empty()) args["cursor"] = cur;
                json r = c.call("library.browse", args); pace();
                if (r.value("result", "") != "ok") { out({{"error", "album_tracks"}, {"reply", r}}); return 1; }
                tracks += r["data"]["items"].size();
                cur = r["data"].value("next_cursor", json()).is_string() ? r["data"]["next_cursor"].get<std::string>() : "";
            } while (!cur.empty());
        }
        long ms = long(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
        out({{"albums", albums}, {"tracks", tracks}, {"calls", calls}, {"ms", ms}});
        return 0;
    }
    if (cmd == "play") {
        if (a.size() < 2) return usage();
        json args = {{"track_id", a[0]}, {"tier", a[1]}, {"client_platform", opt("--platform", "linux")}};
        long long start_ms = std::atoll(opt("--start-ms", "0").c_str());
        if (start_ms > 0) args["start_ms"] = start_ms;
        json r = c.call("stream.request_ticket", args);
        if (r.value("result", "") != "accepted") { out({{"error", "ticket"}, {"reply", r}}); return 1; }
        std::string codec = r["data"]["codec_info"].value("codec", "");
        std::string ticket = r["data"].value("stream_ticket", "");
        if (!fcc_decoder_supports(codec.c_str())) { out({{"error", "unsupported_codec"}, {"codec", codec}}); return 1; }
        fcc_session* ss = fcc_stream_new(st.host.c_str(), st.core_id.c_str(), ticket.c_str());
        Connection sc;
        std::string err;
        if (!sc.open(st.host, st.port, ss, 5000, err)) { out({{"error", err}}); fcc_session_free(ss); return 1; }
        Decode dec(codec.c_str());
        json start, end;
        uint64_t bytes = 0;
        bool failed = false;
        sc.run_until([&](const fcc_event& e) {
            if (e.type == FCC_EV_STREAM_START) start = json::parse(e.json, nullptr, false);
            else if (e.type == FCC_EV_STREAM_DATA) { bytes += e.data_len; dec.write(e.data, e.data_len); }
            else if (e.type == FCC_EV_STREAM_END) { end = json::parse(e.json, nullptr, false); return true; }
            else if (e.type == FCC_EV_FAILED || e.type == FCC_EV_CLOSED) { failed = true; return true; }
            return false;
        }, 120000);
        dec.finish();
        sc.close();
        fcc_session_free(ss);
        json o = dec.summary();
        o["codec"] = codec; o["bytes"] = bytes; o["stream_failed"] = failed;
        o["actual_start_ms"] = start.value("actual_start_ms", -1);
        o["header_bytes"] = start.value("header_bytes", 0);
        o["start_byte"] = start.value("start_byte", 0);
        o["end_byte"] = start.contains("end_byte") && start["end_byte"].is_number_integer() ? start["end_byte"].get<long long>() : -1;
        o["end_reason"] = end.value("reason", "");
        out(o);
        return 0;
    }
    return usage();
}
