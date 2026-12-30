// SPDX-License-Identifier: Apache-2.0
// fidenne-core-client: command-line reference client. Prints one JSON object
// per result on stdout so scripts can check it.
#ifdef _WIN32
#include <winsock2.h>
#include "platform/proc.hpp"
#endif
#include "client.hpp"
#include "common/util.hpp"
#include "net/mdns.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <thread>
#include <vector>
#ifndef _WIN32
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

using namespace fidenne;
using namespace fidenne::client;

namespace {

int usage() {
    std::fprintf(stderr,
        "usage: fidenne-core-client --state <file> <command> ...\n"
        "  discover [--seconds N]             find Cores on the LAN (DNS-SD); no --state needed\n"
        "  pair <host> <port> <code> [--core-id <hex>]\n"
        "  request <host> <port> <name> <platform> [--core-id <hex>]\n"
        "        approval pairing (pair.request/pair.reveal); prints pending+SAS, then waits\n"
        "  info | health\n"
        "  call <cmd> <json-args> [--hold-ms N]  any control command, raw reply\n"
        "  raw <text>                         send raw text after auth\n"
        "  noauth <cmd> <json-args>           command without auth (refusal tests)\n"
        "  wait-event <topic> <key> <value> [--timeout N]\n"
        "                                     wait for one event matching data[key] == value\n"
        "  artwork <hash> <thumb_256|full_1024> <out>\n"
        "  fetch <track_id> <tier> <out> [--start-ms N] [--platform P] [--delay-ms N]\n"
        "        [--chunk-delay-ms N] [--reuse-ticket]\n");
    return 64;
}

void out(const json& j) { std::printf("%s\n", j.dump().c_str()); std::fflush(stdout); }

bool connect_auth(Control& c, const State& st) {
    std::string err;
    if (!c.connect(st.host, st.port, st.core_id, err)) { out({{"error", err}}); return false; }
    if (!c.auth(st, err)) { out({{"error", "auth"}, {"code", err}}); return false; }
    return true;
}

#ifndef _WIN32
void put16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(uint8_t(v >> 8));
    b.push_back(uint8_t(v));
}

std::string ascii_lower(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    return s;
}

std::string first_label_unescaped(const std::string& dotted) {
    std::string out;
    for (size_t i = 0; i < dotted.size(); ++i) {
        char c = dotted[i];
        if (c == '\\' && i + 1 < dotted.size()) { out += dotted[++i]; continue; }
        if (c == '.') break;
        out += c;
    }
    return out;
}
#endif

int run_discover(const std::vector<std::string>& a) {
#ifdef _WIN32
    (void)a;
    out({{"error", "unsupported"}});
    return 1;
#else
    double seconds = 3.0;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i] == "--seconds" && i + 1 < a.size()) {
            char* end = nullptr;
            double v = std::strtod(a[i + 1].c_str(), &end);
            if (!end || *end || !(v > 0.0) || v > 300.0) { out({{"error", "bad_args"}}); return 64; }
            seconds = v;
            ++i;
        } else {
            out({{"error", "bad_args"}});
            return 64;
        }
    }
    std::vector<uint8_t> query;
    put16(query, 0x4644);
    put16(query, 0);
    put16(query, 1);
    put16(query, 0);
    put16(query, 0);
    put16(query, 0);
    for (const char* label : {"_fidenne-core", "_tcp", "local"}) {
        size_t n = std::strlen(label);
        query.push_back(uint8_t(n));
        query.insert(query.end(), label, label + n);
    }
    query.push_back(0);
    put16(query, mdns::PTR);
    put16(query, 1);

    std::vector<in_addr> ifs;
    ifaddrs* list = nullptr;
    if (::getifaddrs(&list) != 0) { out({{"error", "getifaddrs"}}); return 1; }
    std::set<uint32_t> seen;
    for (ifaddrs* i = list; i; i = i->ifa_next) {
        if (!i->ifa_addr || !i->ifa_name || i->ifa_addr->sa_family != AF_INET) continue;
        if (!(i->ifa_flags & IFF_UP) || !(i->ifa_flags & IFF_MULTICAST)) continue;
        const sockaddr_in* sin = reinterpret_cast<const sockaddr_in*>(i->ifa_addr);
        if (sin->sin_addr.s_addr == 0) continue;
        if (seen.insert(sin->sin_addr.s_addr).second) ifs.push_back(sin->sin_addr);
    }
    ::freeifaddrs(list);

    int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) { out({{"error", "socket"}}); return 1; }
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    local.sin_port = 0;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&local), sizeof local) != 0) {
        ::close(fd);
        out({{"error", "bind"}});
        return 1;
    }
    int ttl = 255, loop = 0;
    ::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
    ::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof loop);
    sockaddr_in group{};
    group.sin_family = AF_INET;
    group.sin_port = htons(mdns::kPort);
    inet_pton(AF_INET, "224.0.0.251", &group.sin_addr);
    int sent = 0;
    for (const auto& addr : ifs) {
        ::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &addr, sizeof addr);
        if (::sendto(fd, query.data(), query.size(), 0, reinterpret_cast<sockaddr*>(&group), sizeof group) >= 0) ++sent;
    }

    struct SrvRec { std::string host; uint16_t port = 0; };
    struct TxtRec { bool ok = false; std::string v, id, st, ht; };
    std::map<std::string, std::string> ptrs;   // lower target -> original target
    std::map<std::string, SrvRec> srvs;
    std::map<std::string, TxtRec> txts;
    std::map<std::string, std::string> addrs;
    std::set<std::string> emitted;
    auto process = [&](const std::vector<mdns::Record>& recs) {
        for (const mdns::Record& rec : recs) {
            if (rec.ttl == 0) continue;
            if (rec.type == mdns::PTR) {
                if (mdns::name_equal(rec.name, "_fidenne-core._tcp.local") && !rec.target.empty())
                    ptrs.emplace(ascii_lower(rec.target), rec.target);
            } else if (rec.type == mdns::SRV) {
                if (!rec.target.empty() && rec.port != 0) srvs[ascii_lower(rec.name)] = {rec.target, rec.port};
            } else if (rec.type == mdns::TXT) {
                std::map<std::string, std::string> kv;
                for (const std::string& s : mdns::txt_strings(rec.rdata)) {
                    size_t eq = s.find('=');
                    if (eq == std::string::npos || eq == 0) continue;
                    kv[s.substr(0, eq)] = s.substr(eq + 1);
                }
                auto get = [&](const char* k) {
                    auto it = kv.find(k);
                    return it == kv.end() ? std::string() : it->second;
                };
                TxtRec t;
                t.v = get("v"); t.id = get("id"); t.st = get("st"); t.ht = get("ht");
                bool id_ok = t.id.size() == 16 && std::all_of(t.id.begin(), t.id.end(), [](char c) {
                    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
                });
                bool st_ok = t.st == "unclaimed" || t.st == "ready";
                bool ht_ok = t.ht == "headless" || t.ht == "app";
                t.ok = t.v == "1" && id_ok && st_ok && ht_ok;
                txts[ascii_lower(rec.name)] = t;
            } else if (rec.type == mdns::A) {
                if (rec.rdata.size() == 4) {
                    char buf[INET_ADDRSTRLEN];
                    if (inet_ntop(AF_INET, rec.rdata.data(), buf, sizeof buf)) addrs[ascii_lower(rec.name)] = buf;
                }
            }
        }
    };
    auto emit = [&]() {
        for (const auto& kv : ptrs) {
            const std::string& key = kv.first;
            auto si = srvs.find(key);
            if (si == srvs.end()) continue;
            auto ti = txts.find(key);
            if (ti == txts.end() || !ti->second.ok) continue;
            auto ai = addrs.find(ascii_lower(si->second.host));
            if (ai == addrs.end()) continue;
            const TxtRec& t = ti->second;
            std::string dedup = t.id + "\x1f" + ai->second + "\x1f" + std::to_string(si->second.port);
            if (!emitted.insert(dedup).second) continue;
            out(json{{"name", first_label_unescaped(kv.second)},
                     {"host", ai->second}, {"port", si->second.port},
                     {"v", t.v}, {"id", t.id}, {"st", t.st}, {"ht", t.ht}});
        }
    };

    const int64_t deadline = int64_t(mono_ms_now() + seconds * 1000.0);
    while (int64_t(mono_ms_now()) < deadline) {
        int64_t left = deadline - int64_t(mono_ms_now());
        int wait_ms = int(std::max<int64_t>(0, std::min<int64_t>(left, 1000)));
        pollfd p{fd, POLLIN, 0};
        int pr = ::poll(&p, 1, wait_ms);
        if (pr <= 0) continue;
        uint8_t buf[9000];
        sockaddr_storage src{};
        socklen_t sl = sizeof src;
        ssize_t n = ::recvfrom(fd, buf, sizeof buf, 0, reinterpret_cast<sockaddr*>(&src), &sl);
        if (n <= 0) continue;
        mdns::Message m;
        if (!mdns::parse(buf, size_t(n), m)) continue;
        process(m.an);
        process(m.ar);
        emit();
    }
    ::close(fd);
    if (!ifs.empty() && sent == 0) { out({{"error", "send_failed"}}); return 1; }
    return 0;
#endif
}

} // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data)) return 1;
    struct Cleanup { ~Cleanup() { WSACleanup(); } } cleanup;
    auto utf8 = platform::utf8_args(argc, argv);
    std::vector<char*> pointers;
    for (auto& arg : utf8) pointers.push_back(arg.data());
    argc = int(pointers.size());
    pointers.push_back(nullptr);
    argv = pointers.data();
#else
    std::signal(SIGPIPE, SIG_IGN);
#endif
    std::string state_path, cmd;
    std::vector<std::string> a;
    if (argc >= 2 && std::strcmp(argv[1], "discover") == 0) {
        cmd = "discover";
        a.assign(argv + 2, argv + argc);
    } else if (argc >= 4 && std::strcmp(argv[1], "--state") == 0) {
        state_path = argv[2];
        cmd = argv[3];
        a.assign(argv + 4, argv + argc);
    } else {
        return usage();
    }
    auto opt = [&](const std::string& name, const std::string& def) {
        for (size_t i = 0; i + 1 < a.size(); ++i) if (a[i] == name) return a[i + 1];
        return def;
    };
    auto flag = [&](const std::string& name) { for (auto& x : a) if (x == name) return true; return false; };

    if (cmd == "discover") return run_discover(a);

    if (cmd == "pair") {
        if (a.size() < 3) return usage();
        Control c;
        std::string err;
        if (!c.connect(a[0], std::atoi(a[1].c_str()), opt("--core-id", ""), err)) { out({{"error", err}}); return 1; }
        State st;
        st.host = a[0];
        st.port = std::atoi(a[1].c_str());
        if (!c.pair(a[2], st, err)) { out({{"paired", false}, {"code", err}}); return 1; }
        if (!st.save(state_path)) { out({{"error", "save_state"}}); return 1; }
        out({{"paired", true}, {"device_id", st.device_id}, {"core_id", st.core_id}});
        return 0;
    }

    if (cmd == "request") {
        if (a.size() < 4) return usage();
        Control c;
        std::string err;
        if (!c.connect(a[0], std::atoi(a[1].c_str()), opt("--core-id", ""), err)) { out({{"error", err}}); return 1; }
        State st;
        st.host = a[0];
        st.port = std::atoi(a[1].c_str());
        std::string sas, code;
        if (!c.pair_request(a[2], a[3], st, sas, code)) { out({{"refused", code}}); return 1; }
        out({{"pending", true}, {"sas", sas}});
        if (!c.pair_wait(st, code)) { out({{"refused", code}}); return 1; }
        if (!st.save(state_path)) { out({{"error", "save_state"}}); return 1; }
        out({{"paired", true}, {"role", c.last_role()}, {"device_id", st.device_id}, {"core_id", st.core_id}});
        return 0;
    }

    State st;
    if (!st.load(state_path)) { out({{"error", "no_state"}}); return 1; }

    if (cmd == "noauth") {
        if (a.size() < 2) return usage();
        Control c;
        std::string err;
        if (!c.connect(st.host, st.port, st.core_id, err)) { out({{"error", err}}); return 1; }
        out(c.call(a[0], json::parse(a[1], nullptr, false)));
        return 0;
    }

    Control c;
    if (!connect_auth(c, st)) return 1;

    if (cmd == "info") { out(c.call("core.info", json::object())); return 0; }
    if (cmd == "health") { out(c.call("core.health", json::object())); return 0; }
    if (cmd == "wait-event") {
        if (a.size() < 3) return usage();
        json sub = c.call("events.subscribe", {{"topics", json::array({a[0]})}});
        std::string sub_result = sub.is_object() && sub.contains("result") && sub["result"].is_string()
                                     ? sub["result"].get<std::string>() : std::string();
        if (sub_result != "ok") {
            out({{"error", "subscribe_failed"}, {"reply", sub}});
            return 1;
        }
        int timeout_sec = std::atoi(opt("--timeout", "30").c_str());
        if (timeout_sec < 0) timeout_sec = 0;
        const double deadline = mono_ms_now() + double(timeout_sec) * 1000.0;
        for (;;) {
            double left = deadline - mono_ms_now();
            if (left <= 0) { out({{"error", "timeout"}}); return 1; }
            auto ev = c.next_event(int(std::min<double>(left, 2147480000.0)));
            if (!ev) { out({{"error", "timeout"}}); return 1; }
            if (!ev->is_object()) { out({{"error", "bad_event"}}); return 1; }
            if (ev->contains("error")) { out(*ev); return 1; }
            if (!ev->contains("data") || !(*ev)["data"].is_object()) continue;
            const json& d = (*ev)["data"];
            if (!d.contains(a[1])) continue;
            const json& v = d[a[1]];
            bool match = false;
            if (v.is_string()) {
                match = v.get<std::string>() == a[2];
            } else if (v.is_boolean()) {
                match = a[2] == (v.get<bool>() ? "true" : "false");
            } else if (v.is_number_integer()) {
                match = a[2] == std::to_string(v.get<int64_t>());
            } else if (v.is_number_unsigned()) {
                match = a[2] == std::to_string(v.get<uint64_t>());
            } else if (!v.is_null()) {
                match = v.dump() == a[2];
            }
            if (match) { out(*ev); return 0; }
        }
    }
    if (cmd == "call" && a.size() >= 2) {
        json args = json::parse(a[1], nullptr, false);
        if (args.is_discarded()) { out({{"error", "bad_json_arg"}}); return 1; }
        out(c.call(a[0], args));
        // Keep the session (and anything it owns, like tickets) open a while.
        int hold = std::atoi(opt("--hold-ms", "0").c_str());
        if (hold > 0) std::this_thread::sleep_for(std::chrono::milliseconds(hold));
        return 0;
    }
    if (cmd == "raw" && !a.empty()) { out(c.raw(a[0])); return 0; }
    if (cmd == "artwork" && a.size() >= 3) {
        std::string img;
        json r = c.call("library.artwork", {{"artwork_hash", a[0]}, {"size", a[1]}}, &img);
        if (!img.empty()) write_file_atomic(a[2], reinterpret_cast<const uint8_t*>(img.data()), img.size(), 0644);
        r["received_bytes"] = img.size();
        out(r);
        return 0;
    }
    if (cmd == "fetch" && a.size() >= 3) {
        json args = {{"track_id", a[0]}, {"tier", a[1]}, {"client_platform", opt("--platform", "macos")}};
        int64_t start_ms = std::atoll(opt("--start-ms", "0").c_str());
        if (start_ms) args["start_ms"] = start_ms;
        json r = c.call("stream.request_ticket", args);
        if (r.value("result", "") != "accepted") { out({{"ticket", r}}); return 2; }
        std::string ticket = r["data"].value("stream_ticket", "");
        int delay = std::atoi(opt("--delay-ms", "0").c_str());
        if (delay) std::this_thread::sleep_for(std::chrono::milliseconds(delay));
        std::string data;
        StreamResult sr;
        std::string err;
        double t0 = mono_ms_now();
        bool ok = fetch_stream(st.host, st.port, st.core_id, ticket,
                               [&](const uint8_t* p, size_t n) { data.append(reinterpret_cast<const char*>(p), n); return true; },
                               sr, err, std::atoi(opt("--chunk-delay-ms", "0").c_str()));
        json res = {{"ticket", {{"effective_tier", r["data"]["effective_tier"]}, {"codec_info", r["data"]["codec_info"]}}},
                    {"ok", ok}, {"start", sr.start}, {"end", sr.end}, {"received", sr.received},
                    {"elapsed_ms", int64_t(sr.ended_at_ms - t0)}, {"ended_at_ms", int64_t(sr.ended_at_ms)}};
        if (sr.first_byte_at_ms > 0)
            res["first_byte_ms"] = int64_t(sr.first_byte_at_ms - t0);
        else
            res["first_byte_ms"] = nullptr;
        if (!ok) res["error"] = err;
        if (!data.empty()) {
            res["sha256"] = to_hex(sha256(data));
            write_file_atomic(a[2], reinterpret_cast<const uint8_t*>(data.data()), data.size(), 0644);
            if (r["data"].value("effective_tier", "") != "original") {
                double secs = 0; int ch = 0; int64_t smp = 0;
                bool dec = opus_decode_info(data, secs, ch, smp);
                res["opus"] = {{"valid", dec}, {"seconds", secs}, {"channels", ch}, {"samples_48k", smp}};
            }
        }
        if (flag("--reuse-ticket")) {
            StreamResult s2;
            std::string e2;
            fetch_stream(st.host, st.port, st.core_id, ticket, [](const uint8_t*, size_t) { return true; }, s2, e2);
            res["reuse_end"] = s2.end;
        }
        out(res);
        return ok ? 0 : 3;
    }
    return usage();
}
