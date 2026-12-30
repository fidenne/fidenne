// SPDX-License-Identifier: GPL-3.0-only
// fidenne-core: headless CLI (FR-CLI). Talks to fidenne-cored over the local
// admin socket only.
#include "common/config.hpp"
#include "common/qr_text.hpp"
#include "common/util.hpp"
#include "json.hpp"

#include <climits>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#ifdef _WIN32
#include "platform/ipc.hpp"
#include "platform/files.hpp"
#include "platform/proc.hpp"
#include <thread>
#else
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

using json = nlohmann::json;
using namespace fidenne;

namespace {

std::string sock_path() {
#ifdef _WIN32
    return platform::admin_endpoint(Config::from_env(nullptr).config_dir);
#else
    const char* d = std::getenv("FIDENNE_CONFIG_DIR");
    return std::string(d && *d ? d : "/config") + "/run/admin.sock";
#endif
}

bool call(const json& req, json& resp, int timeout_sec = 15) {
#ifdef _WIN32
    int ms = timeout_sec * 1000;
    auto client = platform::ipc_connect(sock_path(), ms);
    std::string out = req.dump() + "\n", line;
    if (!client || !client->write_all(out.data(), out.size(), ms) || !client->read_line(line, 4u << 20, ms)) return false;
#else
    int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_un sa{};
    sa.sun_family = AF_UNIX;
    std::string p = sock_path();
    std::memcpy(sa.sun_path, p.c_str(), std::min(p.size() + 1, sizeof sa.sun_path - 1));
    if (::connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0) { ::close(fd); return false; }
    timeval tv{timeout_sec, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    // Arguments are the shell's bytes: one that is not UTF-8 must not end this program (strict writer).
    std::string out = req.dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
    if (::write(fd, out.data(), out.size()) != ssize_t(out.size())) { ::close(fd); return false; }
    std::string line;
    char buf[4096];
    for (;;) {
        ssize_t n = ::read(fd, buf, sizeof buf);
        if (n <= 0) break;
        line.append(buf, size_t(n));
        if (line.back() == '\n') break;
        if (line.size() > (4u << 20)) break;
    }
    ::close(fd);
#endif
    resp = json::parse(line, nullptr, false);
    return !resp.is_discarded();
}

std::string when(int64_t t) {
    if (!t) return "-";
    char b[32];
    time_t tt = time_t(t);
    std::strftime(b, sizeof b, "%Y-%m-%d %H:%M:%S", std::localtime(&tt));
    return b;
}

void print_qr(const std::string& text) { std::fputs(qr_text(text).c_str(), stdout); }

int usage() {
    std::fprintf(stderr,
        "usage: fidenne-core <command>\n"
        "  pair                       open a 120 s LAN pairing window (QR + 12-character code); the device becomes admin\n"
        "  status [--json|--quiet]    listeners, databases, roots, sessions, streams\n"
        "  devices list               paired devices with role, platform and name\n"
        "  devices revoke <id>        revoke a device and close its sockets (not the owner)\n"
        "  devices role <id> <role>   owner | admin | listener; owner hands ownership over\n"
        "  folders list               library folders with full paths\n"
        "  folders add <path>         add a library folder (any readable directory)\n"
        "  folders remove <root_id>   remove a folder from the library (music files stay)\n"
        "  settings get [key...]      name bind_mode discovery status_page max_streams max_transcodes\n"
        "                             rescan_interval_min art_cache_mb\n"
        "  settings set key=value...  change settings (keys set by environment variables are locked)\n"
        "  claim                      reopen the claim window for 30 minutes (owner recovery)\n"
        "  rescan                     start an incremental scan (ignored if running)\n"
        "  diag export [--out <p>]    write a diagnostic bundle without secrets or PII\n");
    return 64;
}

// Socket refusal codes (ADMIN.md section 8, PROTOCOL.md section 8.3) with a short explanation.
const char* explain(const std::string& e) {
    if (e == "locked") return "locked by an environment variable (remove it to manage this from the app or CLI)";
    if (e == "exists") return "already a library folder";
    if (e == "overlaps") return "inside or around an existing library folder";
    if (e == "unreadable") return "the Core cannot read that folder";
    if (e == "limit") return "the library already has 32 folders";
    if (e == "unsupported") return "the folder's name (or a folder above it) is not UTF-8 or holds a control character; rename it";
    if (e == "not_found") return "not found";
    if (e == "forbidden") return "the owner cannot be revoked or demoted; give ownership to another device first";
    if (e == "bad_request") return "invalid request";
    if (e == "busy") return "busy, try again";
    if (e == "unknown_command") return "this fidenne-cored does not support that command (update the Core)";
    return "";
}

int fail(const char* what, const json& r) {
    std::string e = r.value("error", "");
    const char* x = explain(e);
    std::fprintf(stderr, "%s failed: %s%s%s\n", what, e.c_str(), *x ? " - " : "", x);
    return 1;
}

std::string opt_str(const json& j, const char* k) { return j.contains(k) && j[k].is_string() ? j[k].get<std::string>() : "-"; }

// settings set key=value, typed by key (words.json settings). Other keys go as strings; the daemon refuses them.
bool parse_setting(const std::string& kv, json& values) {
    size_t eq = kv.find('=');
    if (eq == std::string::npos || eq == 0) return false;
    std::string k = kv.substr(0, eq), v = kv.substr(eq + 1);
    if (k == "discovery" || k == "status_page") {
        if (v == "true" || v == "on" || v == "1" || v == "yes") values[k] = true;
        else if (v == "false" || v == "off" || v == "0" || v == "no") values[k] = false;
        else return false;
    } else if (k == "max_streams" || k == "max_transcodes" || k == "rescan_interval_min" || k == "art_cache_mb") {
        char* end = nullptr;
        long long x = std::strtoll(v.c_str(), &end, 10);
        if (v.empty() || !end || *end) return false;
        values[k] = x;
    } else {
        values[k] = v;
    }
    return true;
}

int no_daemon() { std::fprintf(stderr, "fidenne-core: cannot reach fidenne-cored (admin socket %s)\n", sock_path().c_str()); return 69; }

} // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
    auto args_utf8 = platform::utf8_args(argc, argv);
    std::vector<char*> pointers;
    for (auto& arg : args_utf8) pointers.push_back(arg.data());
    argc = int(pointers.size());
    pointers.push_back(nullptr);
    argv = pointers.data();
#else
    std::signal(SIGPIPE, SIG_IGN);
#endif
    if (argc < 2) return usage();
    std::string cmd = argv[1];
    json r;
    if (cmd == "status") {
        bool quiet = argc > 2 && std::strcmp(argv[2], "--quiet") == 0;
        bool js = argc > 2 && std::strcmp(argv[2], "--json") == 0;
        if (!call({{"cmd", "status"}}, r, 5)) { if (!quiet) no_daemon(); return 1; }
        if (quiet) return r.value("ok", false) ? 0 : 1;   // Docker HEALTHCHECK
        if (js) { std::printf("%s\n", r.dump(2).c_str()); return 0; }
        std::printf("FIDENNE Core %s\n", r.value("version", "").c_str());
        std::printf("core_id       %s\n", r.value("core_id", "").c_str());
        std::printf("serving       %s (%s)\n", r.value("serve_enabled", false) ? "on" : "off", r.value("bind_mode", "").c_str());
        auto& srv = r["server"];
        if (srv["bindings"].empty()) std::printf("listeners     none\n");
        for (auto& b : srv["bindings"]) std::printf("listener      %s:%d (%s)\n", b.value("ip", "").c_str(), b.value("port", 0), b.value("class", "").c_str());
        std::printf("databases     library=%s auth=%s\n", r["db"].value("library", "").c_str(), r["db"].value("auth", "").c_str());
        for (auto& n : r["db"]["library_put_aside"])
            std::printf("  !           a damaged library was put aside as %s; playlists may be missing (ADMIN.md 9)\n", n.get<std::string>().c_str());
        if (r["db"].value("library_damaged", false))
            std::printf("  !           library.db is damaged; playlist changes are refused and new songs may not appear (ADMIN.md 9)\n");
        if (!r["db"]["library_kept_backups"].empty())
            std::printf("  !           library.db was missing at a start; its %d older backups are kept, playlists may be in them (ADMIN.md 9)\n", int(r["db"]["library_kept_backups"].size()));
        for (auto& x : r["roots"]) std::printf("root          %s %s tracks=%lld\n", x.value("path", "").c_str(), x.value("status", "").c_str(), static_cast<long long>(x.value("tracks", 0)));
        auto& t = r["library"]["tracks"];
        std::printf("tracks        online=%lld offline=%lld corrupt=%lld\n", static_cast<long long>(t.value("online", 0)),
                    static_cast<long long>(t.value("offline", 0)), static_cast<long long>(t.value("corrupt", 0)));
        std::printf("scanner       %s\n", r["scanner"].value("scanning", false) ? "scanning" : "idle");
        std::printf("sessions      %d  streams %d  transcodes %d\n", srv.value("sessions", 0), srv.value("streams", 0), srv.value("transcodes", 0));
        std::printf("disk          %s (free %lld MiB)\n", r.value("disk_warning", false) ? "LOW" : "ok", static_cast<long long>(r.value("disk_free_mb", 0)));
        std::printf("uptime        %lld s\n", static_cast<long long>(r.value("uptime_sec", 0)));
        return 0;
    }
    if (cmd == "pair") {
        json before;
        if (!call({{"cmd", "devices.list"}}, before)) return no_daemon();
        size_t n0 = before["devices"].size();
        if (!call({{"cmd", "pair.open"}}, r)) return no_daemon();
        if (!r.value("ok", false)) {
            std::string e = r.value("error", "");
            if (e == "pairing_locked") std::fprintf(stderr, "Pairing is locked after 3 failed attempts. Try again in %lld s.\n", static_cast<long long>(r.value("locked_for_sec", 0)));
            else if (e == "serve_disabled") std::fprintf(stderr, "Serving is off. Set FIDENNE_SERVE_ENABLED=true and restart.\n");
            else std::fprintf(stderr, "pairing failed: %s\n", e.c_str());
            return 1;
        }
        std::string code = r["code"];
        std::string raw;
        for (char c : code) if (c != '-') raw += c;
        std::string addrs;
        for (auto& a : r["lan_addresses"]) {
            std::string ip = a;
            if (!addrs.empty()) addrs += ",";
            addrs += (ip.find(':') != std::string::npos ? "[" + ip + "]" : ip) + ":" + std::to_string(r.value("port", 0));
        }
        std::string uri = "fidenne-core://pair?v=1&id=" + r.value("core_id", "") + "&c=" + raw + "&a=" + addrs;
        print_qr(uri);
        std::printf("\nPairing code:  %s\n", code.c_str());
        std::printf("Core ID:       %s\n", r.value("core_id", "").c_str());
        std::printf("Addresses:     %s\n", addrs.empty() ? "(no LAN listener)" : addrs.c_str());
        std::printf("Expires in %d s. Pairing works only from the same private LAN.\n", r.value("expires_in_sec", 120));
        std::fflush(stdout);
        for (;;) {
#ifdef _WIN32
            std::this_thread::sleep_for(std::chrono::seconds(1));
#else
            ::sleep(1);
#endif
            json st, dl;
            if (!call({{"cmd", "devices.list"}}, dl)) break;
            if (dl["devices"].size() > n0) {
                std::printf("Paired: device %s\n", dl["devices"].back().value("device_id", "").c_str());
                return 0;
            }
            if (!call({{"cmd", "pair.status"}}, st) || !st.value("open", false)) {
                if (st.value("locked_for_sec", 0) > 0) { std::printf("Pairing locked after failed attempts.\n"); return 1; }
                std::printf("Pairing window closed.\n");
                return 1;
            }
        }
        return 1;
    }
    if (cmd == "devices" && argc >= 3) {
        std::string sub = argv[2];
        if (sub == "list") {
            if (!call({{"cmd", "devices.list"}}, r)) return no_daemon();
            std::printf("%-28s %-9s %-8s %-20s %-20s %-8s %s\n", "DEVICE_ID", "ROLE", "PLATFORM", "PAIRED", "LAST_SEEN", "STATE", "NAME");
            for (auto& d : r["devices"])
                std::printf("%-28s %-9s %-8s %-20s %-20s %-8s %s\n", d.value("device_id", "").c_str(), opt_str(d, "role").c_str(),
                            opt_str(d, "platform").c_str(), when(d.value("created_at", 0)).c_str(), when(d.value("last_seen_at", 0)).c_str(),
                            d.value("revoked", false) ? "revoked" : "active", opt_str(d, "name").c_str());
            return 0;
        }
        if (sub == "role" && argc >= 5) {
            if (!call({{"cmd", "devices.set_role"}, {"device_id", argv[3]}, {"role", argv[4]}}, r)) return no_daemon();
            if (!r.value("ok", false)) return fail("role change", r);
            if (r.contains("previous_owner") && r["previous_owner"].is_string())
                std::printf("%s is now the owner; %s is now admin\n", argv[3], r["previous_owner"].get<std::string>().c_str());
            else std::printf("%s is now %s\n", argv[3], r.value("role", "").c_str());
            return 0;
        }
        if (sub == "revoke" && argc >= 4) {
            if (!call({{"cmd", "devices.revoke"}, {"device_id", argv[3]}}, r)) return no_daemon();
            if (!r.value("ok", false)) return fail("revoke", r);
            std::printf("Revoked %s (sockets closed in %lld ms)\n", argv[3], static_cast<long long>(r.value("elapsed_ms", 0)));
            return 0;
        }
        return usage();
    }
    if (cmd == "folders" && argc >= 3) {
        std::string sub = argv[2];
        if (sub == "list") {
            if (!call({{"cmd", "folders.list"}}, r)) return no_daemon();
            if (!r.value("ok", false)) return fail("folders list", r);
            std::printf("%-28s %-10s %-8s %-20s %s\n", "ROOT_ID", "STATE", "TRACKS", "LAST_SCAN", "PATH");
            for (auto& f : r["folders"]) {
                int64_t ls = f["last_scan_ms"].is_number_integer() ? f["last_scan_ms"].get<int64_t>() / 1000 : 0;
                std::string reason;
                if (f.contains("reason") && f["reason"].is_string()) reason = " [" + f["reason"].get<std::string>() + "]";
                std::printf("%-28s %-10s %-8lld %-20s %s%s%s\n", f.value("root_id", "").c_str(), f.value("state", "").c_str(),
                            static_cast<long long>(f.value("tracks", int64_t(0))), when(ls).c_str(), f.value("path", "").c_str(),
                            f.value("locked", false) ? "  (locked)" : "", reason.c_str());
            }
            if (r.value("locked", false)) std::printf("Folders are fixed by FIDENNE_MUSIC_ROOTS or this Core version and cannot be changed here.\n");
            return 0;
        }
        if (sub == "add" && argc >= 4) {
            std::string p = argv[3];
            char buf[PATH_MAX];
#ifdef _WIN32
            if (!fileops::realpath(p.c_str(), buf)) {
                std::fprintf(stderr, "folders add: %s: no such directory\n", argv[3]);
                return 1;
            }
            p = buf;
#else
            if (::realpath(p.c_str(), buf)) p = buf;   // same host: send an absolute path
            if (p.empty() || p[0] != '/') { std::fprintf(stderr, "folders add: %s: no such directory\n", argv[3]); return 1; }
#endif
            if (!utf8_valid(p)) return fail("folders add", {{"error", "unsupported"}});   // the socket takes UTF-8 text only
            if (!call({{"cmd", "folders.add"}, {"path", p}}, r)) return no_daemon();
            if (!r.value("ok", false)) return fail("folders add", r);
            std::printf("Added %s as %s%s\n", r.value("path", p).c_str(), r.value("root_id", "").c_str(),
                        r.value("scan_started", false) ? "; scan started" : "");
            return 0;
        }
        if (sub == "remove" && argc >= 4) {
            if (!call({{"cmd", "folders.remove"}, {"root_id", argv[3]}}, r)) return no_daemon();
            if (!r.value("ok", false)) return fail("folders remove", r);
            std::printf("Removed %s (%lld tracks left the library; the files are untouched)\n", argv[3],
                        static_cast<long long>(r.value("removed_tracks", int64_t(0))));
            return 0;
        }
        return usage();
    }
    if (cmd == "settings" && argc >= 3) {
        std::string sub = argv[2];
        if (sub == "get") {
            json req = {{"cmd", "settings.get"}};
            if (argc > 3) { json k = json::array(); for (int i = 3; i < argc; ++i) k.push_back(argv[i]); req["keys"] = k; }
            if (!call(req, r)) return no_daemon();
            if (!r.value("ok", false)) return fail("settings get", r);
            for (auto& [k, v] : r["values"].items())
                std::printf("%-20s %s%s%s\n", k.c_str(), v["value"].dump().c_str(), v.value("locked", false) ? "  (locked)" : "",
                            v.value("restart_required", false) ? "  (restart to apply)" : "");
            return 0;
        }
        if (sub == "set" && argc >= 4) {
            json values = json::object();
            for (int i = 3; i < argc; ++i)
                if (!parse_setting(argv[i], values)) { std::fprintf(stderr, "settings set: expected key=value, got %s\n", argv[i]); return 64; }
            if (!call({{"cmd", "settings.set"}, {"values", values}}, r)) return no_daemon();
            if (!r.value("ok", false)) return fail("settings set", r);
            std::printf("Applied: %s\n", r["applied"].dump().c_str());
            if (!r["restart_required"].empty()) std::printf("Restart the Core to apply: %s\n", r["restart_required"].dump().c_str());
            return 0;
        }
        return usage();
    }
    if (cmd == "claim") {
        if (!call({{"cmd", "claim.open"}}, r)) return no_daemon();
        if (!r.value("ok", false)) return fail("claim", r);
        std::printf("Claim window open for 30 minutes. The claim code is on the Core's standard output.\n");
        return 0;
    }
    if (cmd == "rescan") {
        if (!call({{"cmd", "rescan"}}, r)) return no_daemon();
        std::printf("%s\n", r.value("started", false) ? "Rescan started." : "A scan is already running; request ignored.");
        return 0;
    }
    if (cmd == "diag" && argc >= 3 && std::strcmp(argv[2], "export") == 0) {
        if (!call({{"cmd", "diag.export"}}, r, 60)) return no_daemon();
        if (!r.value("ok", false)) { std::fprintf(stderr, "export failed\n"); return 1; }
        std::string path = r["path"];
        if (argc >= 5 && std::strcmp(argv[3], "--out") == 0) {
            auto b = read_file_bounded(path, 64u << 20);
            if (!b || !write_file_atomic(argv[4], b->data(), b->size(), 0600)) { std::fprintf(stderr, "cannot write %s\n", argv[4]); return 1; }
            path = argv[4];
        }
        std::printf("Diagnostic bundle: %s\n", path.c_str());
        return 0;
    }
    return usage();
}
