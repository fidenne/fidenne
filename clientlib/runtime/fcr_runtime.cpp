// SPDX-License-Identifier: Apache-2.0
// fidenne_core_runtime: blocking, thread-safe C API over fidenne_core_client
// and the OpenSSL transport (see fidenne_core_runtime.h).
#include "fidenne_core_runtime.h"
#include "fcr_align.hpp"
#include "fidenne_core_client.h"
#include "fcc_hello.hpp"
#include "fcc_openssl.hpp"
#include "fcc_proto.hpp"

#include "json.hpp"
#include <openssl/rand.h>
#include <openssl/ssl.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#else
#include <csignal>
#endif

using json = nlohmann::json;
using Clock = std::chrono::steady_clock;
using fcc_openssl::Connection;
using fcc_openssl::DeviceKey;

namespace {

// Requests are spaced so a client never reaches the Core's 20 requests/s.
constexpr auto kRequestGap = std::chrono::milliseconds(55);
constexpr size_t kDecoderInput = 8 * 1024 * 1024;

char* dup_str(const std::string& s) {
    char* p = static_cast<char*>(std::malloc(s.size() + 1));
    if (!p) return nullptr;
    std::memcpy(p, s.data(), s.size());
    p[s.size()] = 0;
    return p;
}

void set_out(char** out, const std::string& s) {
    if (out) *out = dup_str(s);
}

std::string str(const char* p) { return p ? std::string(p) : std::string(); }

json parse(const char* p) {
    if (!p) return json::object();
    json j = json::parse(p, nullptr, false);
    return j.is_discarded() ? json::object() : j;
}

std::string code_of(const json& j, const std::string& fallback) {
    if (j.is_object()) {
        if (j.contains("code") && j["code"].is_string()) return j["code"].get<std::string>();
        if (j.contains("result") && j["result"].is_string() && j["result"] != "ok") return j["result"].get<std::string>();
    }
    return fallback;
}

// Opens a /control session and waits for the hello.
bool open_control(Connection& conn, fcc_session* s, const std::string& host, int port, int timeout_ms, std::string& err) {
    if (!conn.open(host, port, s, timeout_ms, err)) return false;
    bool ready = conn.run_until([&](const fcc_event& e) {
        if (e.type == FCC_EV_READY) return true;
        if (e.type == FCC_EV_FAILED) { err = code_of(parse(e.json), "failed"); return true; }
        if (e.type == FCC_EV_CLOSED) { err = "closed"; return true; }
        return false;
    }, timeout_ms);
    if (!ready && err.empty()) err = "timeout";
    return ready && err.empty();
}

int timeout_or(int t, int def) { return t > 0 ? t : def; }

// A stream position from the server, bounded so that ms * rate never overflows (at most ~31 years of audio).
constexpr int64_t kMaxStartMs = int64_t(1) << 40;
int64_t clamp_ms(int64_t ms) { return ms < 0 ? 0 : ms > kMaxStartMs ? kMaxStartMs : ms; }
int64_t ms_frames_cap(int64_t frame, uint32_t rate) {
    const int64_t cap = kMaxStartMs / 1000 * int64_t(rate ? rate : 1);
    return frame < 0 ? -1 : frame > cap ? cap : frame;
}

// Server pushes kept for fcr_client_next_event; the oldest is dropped beyond this, and the loss is reported.
constexpr size_t kMaxQueuedEvents = 256;

} // namespace

// ---- client ------------------------------------------------------------

struct fcr_client {
    struct Req {
        std::string cmd, args;
        int64_t id = 0;
        bool done = false;
        std::string reply, err;
        std::vector<uint8_t> data;
    };

    Connection conn;
    fcc_session* s = nullptr;
    DeviceKey key;
    std::thread pump;
    std::mutex m;
    std::condition_variable cv;
    std::atomic<bool> stop{false};
    std::atomic<bool> alive{false};
    std::deque<std::shared_ptr<Req>> outbox;
    std::map<int64_t, std::shared_ptr<Req>> waiting;
    Clock::time_point next_send = Clock::now();
    std::deque<std::string> events;   // server pushes (FCC_EV_EVENT), under m
    uint64_t events_lost = 0;         // dropped since the last fcr_client_next_event, under m
    std::string fail_code;            // why the session ended (FCC_EV_FAILED code, e.g. bad_event), under m; empty = a normal close

    ~fcr_client() {
        stop = true;
        cv.notify_all();
        if (pump.joinable()) pump.join();
        conn.close();
        if (s) fcc_session_free(s);
    }

    void fail_all(const char* why) {
        std::lock_guard<std::mutex> g(m);
        for (auto& r : outbox) { r->err = why; r->done = true; }
        for (auto& kv : waiting) { kv.second->err = why; kv.second->done = true; }
        outbox.clear();
        waiting.clear();
        cv.notify_all();
    }

    void run() {
        while (!stop) {
            {
                std::lock_guard<std::mutex> g(m);
                while (!outbox.empty() && Clock::now() >= next_send) {
                    auto r = outbox.front();
                    outbox.pop_front();
                    int64_t id = 0;
                    const uint32_t st = fcc_control_request(s, r->cmd.c_str(), r->args.c_str(), &id);
                    if (st != FCC_OK) {
                        // FCC_ERR_UNSUPPORTED: the Core does not name the feature (hello.features); the app hides it.
                        r->err = st == FCC_ERR_UNSUPPORTED ? "unsupported" : "request_status";
                        r->done = true;
                        cv.notify_all();
                        continue;
                    }
                    r->id = id;
                    waiting[id] = r;
                    next_send = Clock::now() + kRequestGap;
                }
            }
            const bool up = conn.pump(20);
            fcc_event e;
            while (fcc_session_next_event(s, &e)) {
                if (e.type == FCC_EV_REPLY) {
                    std::lock_guard<std::mutex> g(m);
                    auto it = waiting.find(e.request_id);
                    if (it != waiting.end()) {
                        it->second->reply.assign(e.json ? e.json : "{}");
                        if (e.data && e.data_len) it->second->data.assign(e.data, e.data + e.data_len);
                        it->second->done = true;
                        waiting.erase(it);
                        cv.notify_all();
                    }
                } else if (e.type == FCC_EV_EVENT) {
                    std::lock_guard<std::mutex> g(m);
                    if (events.size() >= kMaxQueuedEvents) { events.pop_front(); ++events_lost; }
                    events.emplace_back(e.json ? e.json : "{}");
                    cv.notify_all();
                } else if (e.type == FCC_EV_FAILED || e.type == FCC_EV_CLOSED) {
                    if (e.type == FCC_EV_FAILED) {
                        std::lock_guard<std::mutex> g(m);
                        fail_code = code_of(parse(e.json), "failed");
                    }
                    alive = false;
                }
            }
            if (!up || !alive) break;
        }
        alive = false;
        std::string why;
        {
            std::lock_guard<std::mutex> g(m);
            why = fail_code.empty() ? "closed" : fail_code;
        }
        fail_all(why.c_str());
    }
    std::string closed_reason() {
        std::lock_guard<std::mutex> g(m);
        return fail_code.empty() ? "closed" : fail_code;
    }
};

// ---- pairing by approval ---------------------------------------------------

struct fcr_pair_req {
    Connection conn;
    fcc_session* s = nullptr;
    bool finished = false;
    ~fcr_pair_req() {
        conn.close();
        if (s) fcc_session_free(s);
    }
};

// ---- play ----------------------------------------------------------------

struct fcr_play {
    Connection conn;
    fcc_session* s = nullptr;
    fcc_decoder* d = nullptr;
    std::thread net;
    std::atomic<bool> stop{false};
    std::atomic<bool> started{false};
    enum class End { Pending, Complete, Cancelled, Failed, Disconnected };
    std::atomic<End> end{End::Pending};
    std::mutex m;
    json start;
    fcr::Aligner al;
    bool ready = false;
    bool have_pcm = false;
    bool holding_last = false;
    float last[8]{}; // fcc_decoder accepts at most eight channels
    std::chrono::milliseconds timeout{12000};
    Clock::time_point hold_deadline{};

    static const char* failure(End state) {
        switch (state) {
        case End::Cancelled: return "stream_cancelled";
        case End::Failed: return "stream_failed";
        case End::Disconnected: return "stream_disconnected";
        default: return nullptr;
        }
    }

    ~fcr_play() {
        stop = true;
        if (net.joinable()) net.join();
        conn.close();
        if (s) fcc_session_free(s);
        if (d) fcc_decoder_free(d);
    }

    // The network thread: reads the stream and writes it into the decoder.
    // A full decoder holds the reads (back-pressure), so memory stays bounded.
    void run() {
        std::deque<std::vector<uint8_t>> pending;
        size_t offset = 0;
        while (!stop && !failure(end)) {
            while (!pending.empty()) {
                auto& front = pending.front();
                size_t taken = 0;
                fcc_decoder_write(d, front.data() + offset, front.size() - offset, &taken);
                offset += taken;
                if (offset < front.size()) break;
                pending.pop_front();
                offset = 0;
            }
            if (!pending.empty()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }
            // The last pump may have queued both data and stream.end.
            if (end == End::Complete) break;
            const bool up = conn.pump(50);
            fcc_event e;
            while (fcc_session_next_event(s, &e)) {
                if (e.type == FCC_EV_STREAM_START) {
                    std::lock_guard<std::mutex> g(m);
                    start = parse(e.json);
                    started = true;
                } else if (e.type == FCC_EV_STREAM_DATA) {
                    if (e.data && e.data_len) pending.emplace_back(e.data, e.data + e.data_len);
                } else if (e.type == FCC_EV_STREAM_END) {
                    const json msg = parse(e.json);
                    const auto why = msg.find("reason");
                    if (why != msg.end() && *why == "complete" && started) end = End::Complete;
                    else if (why != msg.end() && *why == "cancelled") end = End::Cancelled;
                    else end = End::Failed;
                } else if (e.type == FCC_EV_FAILED) {
                    end = End::Failed;
                } else if (e.type == FCC_EV_CLOSED) {
                    end = End::Disconnected;
                }
                if (end != End::Pending) break;
            }
            if (!up && end == End::Pending) end = End::Disconnected;
        }
        fcc_decoder_end_input(d);
    }
};

// ---- C API -----------------------------------------------------------------

extern "C" {

FCR_API uint32_t fcr_abi_version(void) { return FCR_ABI_VERSION; }

FCR_API int fcr_init(void) {
    static std::once_flag once;
    static int result = 1;
    std::call_once(once, [] {
#ifdef _WIN32
        WSADATA w;
        if (WSAStartup(MAKEWORD(2, 2), &w) != 0) return;
#else
        // A write to a connection the Core closed must fail, not end the process.
        struct sigaction old {};
        if (sigaction(SIGPIPE, nullptr, &old) == 0 && old.sa_handler == SIG_DFL) std::signal(SIGPIPE, SIG_IGN);
#endif
        // Never read an openssl.cnf: a configuration file can load code (OPENSSL_CONF, a writable default path).
        result = OPENSSL_init_ssl(OPENSSL_INIT_NO_LOAD_CONFIG, nullptr) == 1 ? 0 : 1;
    });
    return result;
}

FCR_API void fcr_free(void* p) { std::free(p); }

FCR_API int fcr_key_generate(char** out_pem) {
    if (!out_pem) return 1;
    *out_pem = nullptr;
    if (fcr_init() != 0) return 1;
    DeviceKey k;
    if (!k.generate()) return 1;
    std::string pem = k.to_pem();
    if (pem.empty()) return 1;
    *out_pem = dup_str(pem);
    return *out_pem ? 0 : 1;
}

FCR_API int fcr_pair_ex(const char* host, int port, const char* code, const char* key_pem, const char* expected_core_id, const char* name,
                        const char* platform, int timeout_ms, char** out_json) {
    // Every failure carries retry_after_sec (0 unless the Core refused with pairing_locked and told the wait, PROTOCOL §7.1).
    auto refuse = [&](const std::string& why, int64_t retry = 0) {
        set_out(out_json, json{{"paired", false}, {"code", why}, {"retry_after_sec", retry}}.dump());
        return 1;
    };
    if (out_json) *out_json = nullptr;
    if (!host || !*host || port <= 0 || port > 65535 || !code || !key_pem) return refuse("bad_args");
    if (fcr_init() != 0) return refuse("init");
    char norm[13];
    if (fcc_normalize_pair_code(code, norm) != FCC_OK) return refuse("bad_code_format");
    const std::string dev_name = str(name), dev_platform = str(platform);
    if ((!dev_name.empty() && !fcc::name_ok(dev_name)) || (!dev_platform.empty() && !fcc::platform_ok(dev_platform))) return refuse("bad_args");
    DeviceKey key;
    uint8_t point[65];
    if (!key.from_pem(key_pem) || !key.point(point)) return refuse("bad_key");
    const int t = timeout_or(timeout_ms, 10000);
    const std::string pin = str(expected_core_id);
    fcc_session* s = fcc_control_new(host, pin.empty() ? nullptr : pin.c_str());
    if (!s) return refuse("bad_args");
    Connection conn;
    std::string err;
    int rc = 1;
    if (!open_control(conn, s, host, port, t, err)) {
        refuse(err);
    } else {
        // name and platform are validated by the library and put on the wire only when the Core's hello names admin.1.
        const bool meta_sent = fcc_session_has_feature(s, "admin.1") && (!dev_name.empty() || !dev_platform.empty());
        const uint32_t st = fcc_control_pair_ex(s, code, point, dev_name.c_str(), dev_platform.c_str());
        if (st != FCC_OK) {
            // The code and the key were checked above, so an argument error is a name or platform the contract does not allow.
            refuse(st == FCC_ERR_ARG ? "bad_args" : "bad_code_format");
        } else {
            json paired;
            std::string why;
            int64_t retry = 0;
            bool got = conn.run_until([&](const fcc_event& e) {
                if (e.type == FCC_EV_PAIRED) { paired = parse(e.json); return true; }
                if (e.type == FCC_EV_REPLY) { why = code_of(parse(e.json), "refused"); retry = e.json ? fcc_reply_retry_after_sec(e.json) : 0; return true; }
                if (e.type == FCC_EV_FAILED) { why = code_of(parse(e.json), "failed"); return true; }
                if (e.type == FCC_EV_CLOSED) { why = "closed"; return true; }
                return false;
            }, t);
            if (!got) why = "timeout";
            if (why.empty() && paired.is_object() && paired.value("core_id", "").size() == 64) {
                set_out(out_json, json{{"paired", true}, {"core_id", paired.value("core_id", "")}, {"device_id", paired.value("device_id", "")},
                                       {"token", paired.value("token", "")}, {"role", paired.value("role", "")}, {"meta_sent", meta_sent}}.dump());
                rc = 0;
            } else {
                refuse(why.empty() ? "refused" : why, retry);
            }
        }
    }
    conn.close();
    fcc_session_free(s);
    return rc;
}

FCR_API int fcr_pair(const char* host, int port, const char* code, const char* key_pem, const char* expected_core_id, int timeout_ms,
                     char** out_json) {
    return fcr_pair_ex(host, port, code, key_pem, expected_core_id, nullptr, nullptr, timeout_ms, out_json);
}

FCR_API int fcr_hello_probe(const char* host, int port, const char* expected_core_id, int timeout_ms, char** out_json) {
    auto refuse = [&](const std::string& why) { set_out(out_json, json{{"ok", false}, {"code", why}}.dump()); return 1; };
    if (out_json) *out_json = nullptr;
    if (!host || !*host || port <= 0 || port > 65535) return refuse("bad_args");
    if (fcr_init() != 0) return refuse("init");
    // t bounds how long we wait on a silent peer (connect, each TLS/hello read). It is not an overall deadline: a peer that
    // drips bytes can hold the call longer (a whole-call deadline is a later card), so callers must not call this on a UI thread.
    // (std::min) in parentheses: <winsock2.h> pulls in <windows.h>, whose min/max macros break std::min on MSVC.
    const int t = (std::min)(timeout_or(timeout_ms, 5000), 60000);
    const std::string pin = str(expected_core_id);
    fcc_session* s = fcc_control_new(host, pin.empty() ? nullptr : pin.c_str());
    if (!s) return refuse("bad_args");
    Connection conn;
    std::string err;
    json hello;
    int rc = 1;
    const auto t0 = Clock::now();
    bool up = conn.open(host, port, s, t, err);   // a pinned core_id that does not match ends here: core_id_mismatch
    if (up) {
        const int left = (std::max<int>)(1, t - int(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count()));
        up = conn.run_until([&](const fcc_event& e) {
            if (e.type == FCC_EV_READY) { hello = parse(e.json); return true; }
            if (e.type == FCC_EV_FAILED) { err = code_of(parse(e.json), "failed"); return true; }
            if (e.type == FCC_EV_CLOSED) { err = "closed"; return true; }
            return false;
        }, left) && err.empty();
        if (!up && err.empty()) err = "timeout";
    }
    if (up) {
        json out = fcc::hello_summary(hello);
        out["ok"] = true;
        set_out(out_json, out.dump());
        rc = 0;
        // Say goodbye properly: a WebSocket close, no pair and no auth was ever sent.
        fcc_session_close(s);
        conn.pump(0);
    } else {
        refuse(err.empty() ? "failed" : err);
    }
    conn.close();
    fcc_session_free(s);
    return rc;
}

FCR_API fcr_client* fcr_client_open(const char* host, int port, const char* core_id, const char* device_id, const char* token,
                                    const char* key_pem, int timeout_ms, char** out_err) {
    if (out_err) *out_err = nullptr;
    if (!host || !*host || port <= 0 || port > 65535 || !core_id || std::strlen(core_id) != 64 || !device_id || !*device_id || !token ||
        !*token || !key_pem) {
        set_out(out_err, "bad_args");
        return nullptr;
    }
    if (fcr_init() != 0) { set_out(out_err, "init"); return nullptr; }
    std::unique_ptr<fcr_client> c(new fcr_client);
    if (!c->key.from_pem(key_pem)) { set_out(out_err, "bad_key"); return nullptr; }
    const int t = timeout_or(timeout_ms, 10000);
    c->s = fcc_control_new(host, core_id);
    if (!c->s) { set_out(out_err, "bad_args"); return nullptr; }
    std::string err;
    if (!open_control(c->conn, c->s, host, port, t, err)) { set_out(out_err, err); return nullptr; }
    if (fcc_control_auth(c->s, device_id, token, &DeviceKey::sign, &c->key) != FCC_OK) { set_out(out_err, "auth_status"); return nullptr; }
    std::string why;
    bool got = c->conn.run_until([&](const fcc_event& e) {
        if (e.type == FCC_EV_AUTHED) return true;
        if (e.type == FCC_EV_REPLY) { why = code_of(parse(e.json), "refused"); return true; }
        if (e.type == FCC_EV_FAILED) { why = code_of(parse(e.json), "failed"); return true; }
        if (e.type == FCC_EV_CLOSED) { why = "closed"; return true; }
        return false;
    }, t);
    if (!got) why = "timeout";
    if (!why.empty()) { set_out(out_err, why); return nullptr; }
    c->alive = true;
    fcr_client* raw = c.get();
    c->pump = std::thread([raw] { raw->run(); });
    return c.release();
}

FCR_API int fcr_client_request(fcr_client* c, const char* cmd, const char* args_json, int timeout_ms, char** out_json, uint8_t** out_data,
                               size_t* out_len) {
    if (out_json) *out_json = nullptr;
    if (out_data) *out_data = nullptr;
    if (out_len) *out_len = 0;
    auto error = [&](const std::string& why) { set_out(out_json, json{{"error", why}}.dump()); return int(FCR_ERR); };
    if (!c || !cmd || !*cmd) return error("bad_args");
    const std::string args = args_json && *args_json ? args_json : "{}";
    if (!parse(args.c_str()).is_object()) return error("bad_args");
    if (!c->alive) return error(c->closed_reason());
    auto r = std::make_shared<fcr_client::Req>();
    r->cmd = cmd;
    r->args = args;
    std::unique_lock<std::mutex> g(c->m);
    c->outbox.push_back(r);
    const bool finished = c->cv.wait_for(g, std::chrono::milliseconds(timeout_or(timeout_ms, 15000)), [&] { return r->done; });
    if (!finished) {
        for (auto it = c->outbox.begin(); it != c->outbox.end(); ++it) if (*it == r) { c->outbox.erase(it); break; }
        if (r->id) c->waiting.erase(r->id);
        return error("timeout");
    }
    if (!r->err.empty()) return error(r->err);
    set_out(out_json, r->reply);
    if (!r->data.empty() && out_data) {
        *out_data = static_cast<uint8_t*>(std::malloc(r->data.size()));
        if (*out_data) {
            std::memcpy(*out_data, r->data.data(), r->data.size());
            if (out_len) *out_len = r->data.size();
        }
    }
    return FCR_OK;
}

FCR_API int fcr_client_alive(fcr_client* c) { return c && c->alive ? 1 : 0; }

FCR_API void fcr_client_free(fcr_client* c) { delete c; }

FCR_API fcr_play* fcr_play_open(const char* host, int port, const char* core_id, const char* ticket, const char* codec, uint64_t start_frame,
                                uint32_t start_rate_hz, int64_t duration_ms_hint, int timeout_ms, fcr_play_info* info, char** out_err) {
    if (out_err) *out_err = nullptr;
    if (info) std::memset(info, 0, sizeof *info);
    if (!host || !*host || port <= 0 || port > 65535 || !core_id || std::strlen(core_id) != 64 || !ticket || !*ticket || !codec) {
        set_out(out_err, "bad_args");
        return nullptr;
    }
    if (fcr_init() != 0) { set_out(out_err, "init"); return nullptr; }
    if (!fcc_decoder_supports(codec)) { set_out(out_err, "unsupported_codec"); return nullptr; }
    std::unique_ptr<fcr_play> p(new fcr_play);
    p->d = fcc_decoder_new(codec, kDecoderInput);
    p->s = fcc_stream_new(host, core_id, ticket);
    if (!p->d || !p->s) { set_out(out_err, "bad_args"); return nullptr; }
    const int t = timeout_or(timeout_ms, 12000);
    p->timeout = std::chrono::milliseconds(t);
    std::string err;
    if (!p->conn.open(host, port, p->s, t, err)) { set_out(out_err, err); return nullptr; }
    fcr_play* raw = p.get();
    p->net = std::thread([raw] { raw->run(); });

    // The Core's stream.start and the decoder's format come moments after the first bytes.
    const auto deadline = Clock::now() + std::chrono::milliseconds(t);
    fcc_pcm_format f{};
    for (;;) {
        const uint32_t st = fcc_decoder_format(p->d, &f);
        const auto end = p->end.load();
        if (const char* why = fcr_play::failure(end)) { set_out(out_err, why); return nullptr; }
        if (st == FCC_OK && f.rate_hz > 0 && f.channels > 0 && p->started) break;
        if (st != FCC_OK && st != FCC_AGAIN) { set_out(out_err, "damaged"); return nullptr; }
        if (end == fcr_play::End::Complete && st == FCC_AGAIN && fcc_decoder_frames_read(p->d) == 0 && Clock::now() >= deadline) { set_out(out_err, "damaged"); return nullptr; }
        if (Clock::now() >= deadline) { set_out(out_err, "timeout"); return nullptr; }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    // The place was asked in the player's frames (the track's rate); an Opus tier plays at 48 kHz.
    if (start_rate_hz > 0 && start_rate_hz != f.rate_hz) start_frame = start_frame * f.rate_hz / start_rate_hz;
    const uint64_t by_duration = duration_ms_hint > 0 ? uint64_t(duration_ms_hint) * f.rate_hz / 1000 : 0;
    const uint64_t total = f.total_frames > 0 ? f.total_frames : by_duration;
    if (total == 0 || start_frame >= total) { set_out(out_err, total == 0 ? "damaged" : "past_end"); return nullptr; }
    // Where the Core's stream begins: its exact first frame when the Core says so (actual_start_frame), else the
    // millisecond (rounded down by the Core, so up to a millisecond early).
    int64_t actual_ms = 0, actual_exact = -1;
    {
        std::lock_guard<std::mutex> g(p->m);
        // Integers only: get<int64_t>() of a float such as 1e300 is an out-of-range conversion (undefined behaviour).
        if (p->start.is_object()) {
            const auto ms = p->start.find("actual_start_ms");
            if (ms != p->start.end() && ms->is_number_integer()) actual_ms = clamp_ms(ms->get<int64_t>());
            const auto fr = p->start.find("actual_start_frame");
            if (fr != p->start.end() && fr->is_number_integer()) actual_exact = ms_frames_cap(fr->get<int64_t>(), f.rate_hz);
        }
    }
    const uint64_t actual_frame = actual_exact >= 0 ? uint64_t(actual_exact) : actual_ms > 0 ? uint64_t(actual_ms) * f.rate_hz / 1000 : 0;
    p->al = fcr::Aligner::make(f.channels, f.rate_hz, start_frame, actual_frame, total);
    p->ready = true;
    if (info) {
        info->rate_hz = f.rate_hz;
        info->channels = f.channels;
        info->bits = f.bits;
        info->total_frames = total;
        info->start_frame = start_frame;
        info->actual_start_ms = actual_ms;
        info->actual_start_frame = actual_frame;
    }
    return p.release();
}

FCR_API int fcr_play_read(fcr_play* p, float* out, uint32_t max_frames, uint32_t* got) {
    if (got) *got = 0;
    if (!p || !out || !got) return FCR_ERR;
    if (!p->ready) return FCR_AGAIN;
    using End = fcr_play::End;
    const auto end = p->end.load();
    if (end == End::Cancelled) return FCR_ERR;
    if (end == End::Failed || end == End::Disconnected) return FCR_ERR_DECODE;

    if (p->holding_last) {
        if (!max_frames) return FCR_AGAIN;
        // Keep draining excess PCM so a full decoder cannot prevent the
        // network thread from ever reaching stream.end. One read per poll.
        uint32_t extra = 0;
        const auto r = fcc_decoder_read_f32(p->d, out, max_frames, &extra);
        if (r == FCC_OK || r == FCC_AGAIN) return FCR_AGAIN;
        if (r != FCC_ERR_CLOSED) return FCR_ERR_DECODE;
        // The open timeout also bounds the wait for stream.end once every declared frame is decoded.
        if (end != End::Complete) return Clock::now() >= p->hold_deadline ? int(FCR_ERR_DECODE) : int(FCR_AGAIN);
        std::memcpy(out, p->last, p->al.channels * sizeof(float));
        p->holding_last = false;
        *got = 1;
        return FCR_OK;
    }

    // Decoder EOF alone must never authorize the aligner's short-tail padding.
    auto source = [p, end](float* o, uint32_t n, uint32_t* g) {
        const auto r = fcc_decoder_read_f32(p->d, o, n, g);
        if (r == FCC_OK && *g > p->al.drop) p->have_pcm = true;
        return r == FCC_ERR_CLOSED && end == End::Pending ? uint32_t(FCC_AGAIN) : r;
    };
    const bool allow_tail = end == End::Complete && p->have_pcm;
    const int rc = p->al.read(out, max_frames, got, source, !allow_tail);
    if (rc != FCR_OK || p->al.remaining) return rc;

    // A caller may stop at the declared count without polling for FCR_CLOSED.
    if (p->al.channels > 8) { *got = 0; return FCR_ERR_DECODE; }
    --*got;
    std::memcpy(p->last, out + size_t(*got) * p->al.channels, p->al.channels * sizeof(float));
    p->holding_last = true;
    p->hold_deadline = Clock::now() + p->timeout;
    return *got ? FCR_OK : FCR_AGAIN;
}

FCR_API void fcr_play_free(fcr_play* p) { delete p; }

FCR_API int fcr_client_next_event(fcr_client* c, int timeout_ms, char** out_json) {
    if (out_json) *out_json = nullptr;
    if (!c || !out_json) return FCR_ERR;
    std::unique_lock<std::mutex> g(c->m);
    c->cv.wait_for(g, std::chrono::milliseconds(timeout_ms > 0 ? timeout_ms : 0),
                   [&] { return !c->events.empty() || c->events_lost || !c->alive; });
    if (c->events_lost) {
        set_out(out_json, json{{"type", "event"}, {"topic", "lost"}, {"data", {{"count", c->events_lost}}}}.dump());
        c->events_lost = 0;
        return FCR_OK;
    }
    if (!c->events.empty()) {
        set_out(out_json, c->events.front());
        c->events.pop_front();
        return FCR_OK;
    }
    if (c->alive) return FCR_AGAIN;
    // Down: say why when the session failed (e.g. bad_event), so a protocol break is told apart from a normal close.
    if (!c->fail_code.empty()) set_out(out_json, json{{"type", "closed"}, {"code", c->fail_code}}.dump());
    return FCR_CLOSED;
}

FCR_API fcr_pair_req* fcr_pair_request_open(const char* host, int port, const char* key_pem, const char* expected_core_id, const char* name,
                                            const char* platform, int timeout_ms, char** out_json) {
    auto refuse = [&](const std::string& why) { set_out(out_json, json{{"paired", false}, {"code", why}}.dump()); return nullptr; };
    if (out_json) *out_json = nullptr;
    if (!host || !*host || port <= 0 || port > 65535 || !key_pem || !name || !*name || !platform || !*platform) return refuse("bad_args");
    if (fcr_init() != 0) return refuse("init");
    DeviceKey key;
    uint8_t point[65];
    if (!key.from_pem(key_pem) || !key.point(point)) return refuse("bad_key");
    const int t = timeout_or(timeout_ms, 10000);
    const std::string pin = str(expected_core_id);
    std::unique_ptr<fcr_pair_req> r(new fcr_pair_req);
    r->s = fcc_control_new(host, pin.empty() ? nullptr : pin.c_str());
    if (!r->s) return refuse("bad_args");
    std::string err;
    if (!open_control(r->conn, r->s, host, port, t, err)) return refuse(err);
    // A fresh device_nonce for the commit (contract v1.1 §7.3); the session wipes its copy once revealed.
    uint8_t nonce[32];
    if (RAND_bytes(nonce, sizeof nonce) != 1) return refuse("random");
    const uint32_t st = fcc_control_pair_request(r->s, point, nonce, name, platform, &DeviceKey::sign, &key);
    OPENSSL_cleanse(nonce, sizeof nonce);
    if (st == FCC_ERR_UNSUPPORTED) return refuse("unsupported");   // the Core has no pair.approve.1: pair with a code
    if (st != FCC_OK) return refuse("bad_args");
    json pending;
    std::string why;
    const bool got = r->conn.run_until([&](const fcc_event& e) {
        if (e.type == FCC_EV_PAIR_PENDING) { pending = parse(e.json); return true; }
        if (e.type == FCC_EV_REPLY) { why = code_of(parse(e.json), "refused"); return true; }
        if (e.type == FCC_EV_FAILED) { why = code_of(parse(e.json), "failed"); return true; }
        if (e.type == FCC_EV_CLOSED) { why = "closed"; return true; }
        return false;
    }, t);
    if (!got && why.empty()) why = "timeout";
    if (!why.empty() || !pending.is_object()) return refuse(why.empty() ? "refused" : why);
    set_out(out_json, json{{"pending", true}, {"core_id", std::string(fcc_session_core_id(r->s))},
                           {"request_id", pending.value("request_id", "")}, {"sas", pending.value("sas", "")},
                           {"expires_in_sec", pending.value("expires_in_sec", int64_t(0))}}.dump());
    return r.release();
}

FCR_API int fcr_pair_request_wait(fcr_pair_req* r, int timeout_ms, char** out_json) {
    auto refuse = [&](const std::string& why) { set_out(out_json, json{{"paired", false}, {"code", why}}.dump()); return int(FCR_ERR); };
    if (out_json) *out_json = nullptr;
    if (!r || !r->s) return refuse("bad_args");
    if (r->finished) return refuse("closed");
    json paired;
    std::string why;
    const bool got = r->conn.run_until([&](const fcc_event& e) {
        if (e.type == FCC_EV_PAIRED) { paired = parse(e.json); return true; }
        if (e.type == FCC_EV_REPLY) { why = code_of(parse(e.json), "refused"); return true; }
        if (e.type == FCC_EV_FAILED) { why = code_of(parse(e.json), "failed"); return true; }
        if (e.type == FCC_EV_CLOSED) { why = "closed"; return true; }
        return false;
    }, timeout_or(timeout_ms, 1000));
    if (!got && why.empty()) {
        if (fcc_session_is_done(r->s)) why = "closed";
        else return FCR_AGAIN;   // still waiting for an admin: call again (the Core expires a request after 120 s)
    }
    r->finished = true;
    if (why.empty() && paired.is_object() && paired.value("core_id", "").size() == 64) {
        set_out(out_json, json{{"paired", true}, {"core_id", paired.value("core_id", "")}, {"device_id", paired.value("device_id", "")},
                               {"token", paired.value("token", "")}, {"role", paired.value("role", "")}}.dump());
        return FCR_OK;
    }
    return refuse(why.empty() ? "refused" : why);
}

FCR_API void fcr_pair_request_free(fcr_pair_req* r) { delete r; }

} // extern "C"
