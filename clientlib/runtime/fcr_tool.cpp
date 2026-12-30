// SPDX-License-Identifier: Apache-2.0
// fcr-tool: drives the fidenne_core_bridge shared library (the fcr_* runtime
// the Windows app calls by FFI) against a real fidenne-cored. Used by
// tests/fcr_e2e.sh. One JSON object per line on stdout.
#include "fidenne_core_runtime.h"
#include "fidenne_core_client.h"   // decode-slice only: the local reference decode

#include "json.hpp"
#include <openssl/evp.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

using json = nlohmann::json;
using Clock = std::chrono::steady_clock;

namespace {

void out(const json& j) { std::printf("%s\n", j.dump().c_str()); std::fflush(stdout); }

int usage() {
    std::fprintf(stderr,
        "usage: fcr-tool --state <file> <command> ...   (probe also works as: fcr-tool probe ...)\n"
        "  hello <host> <port> [--core-id <hex>] [--timeout-ms N]   pre-auth hello probe (the state file is not used)\n"
        "  probe <host> <port> [--core-id <hex>] [--timeout-ms N]   same hello probe as hello, with or without --state\n"
        "  approve-wait <host> <port> <name> <platform> [--core-id <hex>] [--timeout-ms N]\n"
        "               approval pairing: prints {\"sas\":\"...\"} first, waits for the admin, saves state on success\n"
        "  pair <host> <port> <code> [--core-id <hex>] [--name <text>] [--platform <p>]\n"
        "  call <cmd> <json-args>\n"
        "  events <topic,topic> <milliseconds>   subscribe (its reply first), then one line per server push\n"
        "  artwork <hash> <size>\n"
        "  browse-all                         every track of section recent, 100 a page\n"
        "  burst <n> <threads>                n core.info calls from several threads at once\n"
        "  play <track_id> <tier> [--start-ms N --rate HZ] [--cancel-after-frames N]\n"
        "  decode-slice <codec> <path> <start_frame> <count> [<first_audio_frame>]   local reference;\n"
        "               frames before first_audio_frame are silence (a stream that began after the place)\n");
    return 64;
}

struct Sha {
    EVP_MD_CTX* md = EVP_MD_CTX_new();
    Sha() { EVP_DigestInit_ex(md, EVP_sha256(), nullptr); }
    ~Sha() { EVP_MD_CTX_free(md); }
    void add(const float* p, size_t n) { EVP_DigestUpdate(md, p, n * sizeof(float)); }
    std::string hex() {
        unsigned char h[32]; unsigned l = 0;
        EVP_DigestFinal_ex(md, h, &l);
        static const char* d = "0123456789abcdef";
        std::string s;
        for (unsigned i = 0; i < l; ++i) { s += d[h[i] >> 4]; s += d[h[i] & 15]; }
        return s;
    }
};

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

std::string take(char* p) { std::string s = p ? p : ""; fcr_free(p); return s; }

// A string field, checked before any access (JSON_NOEXCEPTION: .value()/.get<T>() on a wrong type aborts).
std::string jstr(const json& j, const char* k) {
    if (!j.is_object()) return {};
    auto it = j.find(k);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

// `hello` and `probe` are the same pre-auth probe (fcr_hello_probe); the state file is not used.
int probe_command(const std::vector<std::string>& a) {
    if (a.size() < 2) return usage();
    auto opt = [&](const std::string& n, const std::string& def) {
        for (size_t i = 0; i + 1 < a.size(); ++i) if (a[i] == n) return a[i + 1];
        return def;
    };
    const std::string pin = opt("--core-id", "");
    char* js = nullptr;
    const int rc = fcr_hello_probe(a[0].c_str(), std::atoi(a[1].c_str()), pin.empty() ? nullptr : pin.c_str(),
                                   std::atoi(opt("--timeout-ms", "5000").c_str()), &js);
    json r = json::parse(take(js), nullptr, false);
    out(r.is_discarded() ? json{{"error", "bad_json"}} : r);
    return rc;
}

json call(fcr_client* c, const std::string& cmd, const json& args, std::vector<uint8_t>* bin = nullptr) {
    char* js = nullptr; uint8_t* data = nullptr; size_t len = 0;
    fcr_client_request(c, cmd.c_str(), args.dump().c_str(), 15000, &js, &data, &len);
    if (bin && data) bin->assign(data, data + len);
    fcr_free(data);
    json r = json::parse(take(js), nullptr, false);
    return r.is_discarded() ? json{{"error", "bad_json"}} : r;
}

} // namespace

int main(int argc, char** argv) {
    if (fcr_init() != 0) { out({{"error", "init"}}); return 1; }
    if (fcr_abi_version() != FCR_ABI_VERSION) { out({{"error", "abi"}}); return 1; }
    if (argc >= 2 && std::strcmp(argv[1], "decode-slice") == 0) {
        if (argc < 6) return usage();
        std::ifstream f(argv[3], std::ios::binary);
        std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        const uint64_t start = std::strtoull(argv[4], nullptr, 10), count = std::strtoull(argv[5], nullptr, 10);
        const uint64_t first_audio = argc >= 7 ? std::strtoull(argv[6], nullptr, 10) : 0;
        std::vector<float> silence(8, 0.f);
        fcc_decoder* d = fcc_decoder_new(argv[2], 0);
        if (!d) { out({{"error", "unsupported_codec"}}); return 1; }
        size_t off = 0; uint64_t seen = 0, kept = 0; Sha sha; std::vector<float> buf(4096 * 8); bool ended = false;
        fcc_pcm_format fmt{};
        auto drain = [&] {
            for (;;) {
                uint32_t got = 0;
                uint32_t r = fcc_decoder_read_f32(d, buf.data(), 4096, &got);
                if (got) {
                    fcc_decoder_format(d, &fmt);
                    for (uint32_t i = 0; i < got; ++i, ++seen)
                        if (seen >= start && kept < count) {
                            sha.add(seen < first_audio ? silence.data() : buf.data() + size_t(i) * fmt.channels, fmt.channels);
                            ++kept;
                        }
                }
                if (r == FCC_AGAIN && got == 0) return;
                if (r == FCC_ERR_CLOSED || r == FCC_ERR_DECODE) { ended = true; return; }
            }
        };
        while (off < bytes.size()) { size_t t = 0; fcc_decoder_write(d, bytes.data() + off, bytes.size() - off, &t); off += t; drain(); if (!t) std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
        fcc_decoder_end_input(d);
        while (!ended) { drain(); std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
        fcc_decoder_free(d);
        out({{"frames", kept}, {"decoded", seen}, {"pcm_sha256", sha.hex()}});
        return 0;
    }
    if (argc >= 2 && std::strcmp(argv[1], "probe") == 0) {
        return probe_command(std::vector<std::string>(argv + 2, argv + argc));
    }
    if (argc < 4 || std::strcmp(argv[1], "--state") != 0) return usage();
    std::string state_path = argv[2], cmd = argv[3];
    std::vector<std::string> a(argv + 4, argv + argc);
    auto opt = [&](const std::string& n, const std::string& def) { for (size_t i = 0; i + 1 < a.size(); ++i) if (a[i] == n) return a[i + 1]; return def; };

    if (cmd == "hello" || cmd == "probe") return probe_command(a);

    if (cmd == "pair") {
        if (a.size() < 3) return usage();
        State st; st.host = a[0]; st.port = std::atoi(a[1].c_str());
        char* pem = nullptr;
        if (fcr_key_generate(&pem) != 0) { out({{"error", "keygen"}}); return 1; }
        st.key_pem = take(pem);
        const std::string pin = opt("--core-id", "");
        char* js = nullptr;
        int rc = fcr_pair_ex(st.host.c_str(), st.port, a[2].c_str(), st.key_pem.c_str(), pin.empty() ? nullptr : pin.c_str(),
                            opt("--name", "").c_str(), opt("--platform", "").c_str(), 8000, &js);
        json r = json::parse(take(js), nullptr, false);
        if (rc == 0) {
            st.core_id = r.value("core_id", ""); st.device_id = r.value("device_id", ""); st.token = r.value("token", "");
            st.save(state_path);
            r.erase("token");
        }
        out(r);
        return rc;
    }

    if (cmd == "approve-wait") {
        if (a.size() < 4) return usage();
        State st; st.host = a[0]; st.port = std::atoi(a[1].c_str());
        char* pem = nullptr;
        if (fcr_key_generate(&pem) != 0) { out({{"error", "keygen"}}); return 1; }
        st.key_pem = take(pem);
        const std::string pin = opt("--core-id", "");
        const int t_in = std::atoi(opt("--timeout-ms", "130000").c_str());
        const int t = t_in > 0 ? t_in : 130000;
        char* js = nullptr;
        fcr_pair_req* req = fcr_pair_request_open(st.host.c_str(), st.port, st.key_pem.c_str(),
                                                  pin.empty() ? nullptr : pin.c_str(), a[2].c_str(), a[3].c_str(), t, &js);
        if (!req) {
            json r = json::parse(take(js), nullptr, false);
            out(r.is_discarded() ? json{{"error", "bad_json"}} : r);
            return 1;
        }
        json opened = json::parse(take(js), nullptr, false);
        const std::string sas = jstr(opened, "sas");
        if (sas.empty()) {
            fcr_pair_request_free(req);
            out({{"error", "no_sas"}});
            return 1;
        }
        out({{"sas", sas}});   // flushed by out(): the caller compares this before the answer comes
        // Wait until the overall deadline (monotonic), polling through FCR_AGAIN.
        const auto deadline = Clock::now() + std::chrono::milliseconds(t);
        int rc = 1;
        json result;
        bool have_result = false;
        while (Clock::now() < deadline) {
            const int left = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count());
            if (left <= 0) break;
            char* wjs = nullptr;
            const int wrc = fcr_pair_request_wait(req, left, &wjs);
            const std::string ws = take(wjs);
            if (wrc == FCR_AGAIN) continue;
            rc = wrc;
            result = json::parse(ws, nullptr, false);
            have_result = true;
            break;
        }
        fcr_pair_request_free(req);
        if (!have_result) {
            out(json{{"paired", false}, {"code", "timeout"}});
            return 1;
        }
        if (rc == 0 && result.is_object()) {
            const auto paired_it = result.find("paired");
            const bool paired = paired_it != result.end() && paired_it->is_boolean() && paired_it->get<bool>();
            const std::string core_id = jstr(result, "core_id"), device_id = jstr(result, "device_id"), token = jstr(result, "token");
            if (paired && !core_id.empty() && !device_id.empty() && !token.empty()) {
                st.core_id = core_id; st.device_id = device_id; st.token = token;
                st.save(state_path);
                result.erase("token");
                out(result);
                return 0;
            }
        }
        if (result.is_discarded()) out(json{{"error", "bad_json"}});
        else {
            if (result.is_object()) result.erase("token");
            out(result);
        }
        return rc == 0 ? 1 : rc;
    }

    State st;
    if (!st.load(state_path)) { out({{"error", "no_state"}}); return 1; }
    char* err = nullptr;
    fcr_client* c = fcr_client_open(st.host.c_str(), st.port, st.core_id.c_str(), st.device_id.c_str(), st.token.c_str(), st.key_pem.c_str(), 8000, &err);
    if (!c) { out({{"error", take(err)}}); return 1; }
    int rc = 0;
    if (cmd == "call" && a.size() >= 2) {
        out(call(c, a[0], json::parse(a[1], nullptr, false)));
    } else if (cmd == "events" && a.size() >= 2) {
        json topics = json::array();
        for (size_t at = 0, end = 0; end != std::string::npos; at = end + 1) {
            end = a[0].find(',', at);
            topics.push_back(a[0].substr(at, end == std::string::npos ? end : end - at));
        }
        out(call(c, "events.subscribe", {{"topics", topics}}));
        std::fflush(stdout);
        const auto until = Clock::now() + std::chrono::milliseconds(std::atoi(a[1].c_str()));
        while (Clock::now() < until) {
            char* js = nullptr;
            const int r = fcr_client_next_event(c, 100, &js);
            const std::string line = take(js);
            if (!line.empty()) { std::printf("%s\n", line.c_str()); std::fflush(stdout); }
            if (r == FCR_CLOSED) break;
        }
    } else if (cmd == "artwork" && a.size() >= 2) {
        std::vector<uint8_t> bin;
        json r = call(c, "library.artwork", {{"artwork_hash", a[0]}, {"size", a[1]}}, &bin);
        out({{"result", r.value("result", r.value("error", ""))}, {"bytes", bin.size()}, {"declared", r.contains("data") ? r["data"].value("bytes", -1) : -1}});
    } else if (cmd == "browse-all") {
        size_t tracks = 0, pages = 0; std::string cursor; auto t0 = Clock::now();
        do {
            json args = {{"section", "recent"}, {"limit", 100}};
            if (!cursor.empty()) args["cursor"] = cursor;
            json r = call(c, "library.browse", args); ++pages;
            if (r.value("result", "") != "ok") { out({{"error", "browse"}, {"reply", r}}); rc = 1; break; }
            tracks += r["data"]["items"].size();
            cursor = r["data"].value("next_cursor", json()).is_string() ? r["data"]["next_cursor"].get<std::string>() : "";
        } while (!cursor.empty());
        if (!rc) out({{"tracks", tracks}, {"pages", pages}, {"ms", std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count()}});
    } else if (cmd == "burst" && a.size() >= 2) {
        const int n = std::atoi(a[0].c_str()), th = std::atoi(a[1].c_str());
        std::atomic<int> ok{0}, limited{0}, other{0}, next{0};
        std::vector<std::thread> ts;
        auto t0 = Clock::now();
        for (int i = 0; i < th; ++i) ts.emplace_back([&] {
            while (next.fetch_add(1) < n) {
                json r = call(c, "core.info", json::object());
                const std::string res = r.value("result", "");
                if (res == "ok") ++ok; else if (r.value("code", "") == "rate_limited") ++limited; else ++other;
            }
        });
        for (auto& t : ts) t.join();
        out({{"ok", ok.load()}, {"rate_limited", limited.load()}, {"other", other.load()},
             {"ms", std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count()}});
    } else if (cmd == "play" && a.size() >= 2) {
        json meta = call(c, "library.track_meta", {{"track_id", a[0]}, {"client_platform", "windows"}});
        json md = meta.value("data", json::object());
        uint64_t hint_rate = std::strtoull(opt("--rate", "0").c_str(), nullptr, 10);
        if (!hint_rate && md.contains("format") && md["format"].is_object()) hint_rate = md["format"].value("sample_rate_hz", 0);
        const int64_t dur = md.value("duration_ms", 0);
        const long long start_ms = std::atoll(opt("--start-ms", "0").c_str());
        json args = {{"track_id", a[0]}, {"tier", a[1]}, {"client_platform", "windows"}};
        if (start_ms > 0) args["start_ms"] = start_ms;
        json r = call(c, "stream.request_ticket", args);
        if (r.value("result", "") == "refused" && r.value("code", "") == "changed") {
            std::this_thread::sleep_for(std::chrono::milliseconds(700));
            r = call(c, "stream.request_ticket", args);
        }
        if (r.value("result", "") != "accepted") { out({{"error", "ticket"}, {"reply", r}}); fcr_client_free(c); return 1; }
        const std::string codec = r["data"]["codec_info"].value("codec", "");
        const std::string ticket = r["data"].value("stream_ticket", "");
        // The player asks in its own frames (the track's rate); the runtime converts for an Opus tier.
        const uint64_t start_frame = start_ms > 0 ? uint64_t(start_ms) * hint_rate / 1000 : 0;
        fcr_play_info info{};
        char* perr = nullptr;
        auto t_open = Clock::now();
        fcr_play* p = fcr_play_open(st.host.c_str(), st.port, st.core_id.c_str(), ticket.c_str(), codec.c_str(), start_frame, uint32_t(hint_rate), dur, 12000, &info, &perr);
        if (!p) { out({{"error", take(perr)}, {"codec", codec}}); fcr_client_free(c); return 1; }
        const long long cancel_after = std::atoll(opt("--cancel-after-frames", "0").c_str());
        std::vector<float> buf(4096 * info.channels);
        Sha sha; uint64_t frames = 0; int last = FCR_OK; bool cancelled = false;
        auto deadline = Clock::now() + std::chrono::seconds(120);
        while (Clock::now() < deadline) {
            uint32_t got = 0;
            last = fcr_play_read(p, buf.data(), 4096, &got);
            if (got) { sha.add(buf.data(), size_t(got) * info.channels); frames += got; }
            if (cancel_after > 0 && frames >= uint64_t(cancel_after)) { cancelled = true; break; }
            if (last == FCR_CLOSED || last == FCR_ERR_DECODE || last == FCR_ERR) break;
            if (last == FCR_AGAIN) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        auto t_free = Clock::now();
        fcr_play_free(p);
        const long long free_ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t_free).count();
        out({{"codec", codec}, {"rate_hz", info.rate_hz}, {"channels", info.channels}, {"bits", info.bits}, {"total_frames", info.total_frames},
             {"start_frame", info.start_frame}, {"actual_start_ms", info.actual_start_ms}, {"actual_start_frame", info.actual_start_frame}, {"frames", frames}, {"pcm_sha256", sha.hex()},
             {"end", last == FCR_CLOSED ? "closed" : last == FCR_ERR_DECODE ? "decode_error" : cancelled ? "cancelled" : "other"},
             {"open_ms", std::chrono::duration_cast<std::chrono::milliseconds>(t_free - t_open).count()}, {"free_ms", free_ms}});
    } else {
        rc = usage();
    }
    fcr_client_free(c);
    return rc;
}
