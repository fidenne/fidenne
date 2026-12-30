// SPDX-License-Identifier: Apache-2.0
// C-03: admin RPC + roles + names.
//   1. The embedded word table equals tests/contract/words.json (admin.1 session words, settings).
//   2. Every messages.json case of an admin.1 word runs against AdminRpc: schema cases must fail
//      the argument schema, every other case is set up and must give the vector's result and code
//      (ok data compared with the vector, ids as wildcards). A case without a scenario fails.
//   3. auth.db v1 -> v2 migration: roles, nothing lost, backup first, idempotent, crash safe
//      (rollback and a real process exit mid-migration), newer / corrupt files fail closed.
//   4. folders.browse confinement (symlink escape), no file names in replies.
//   5. Local socket parity (ADMIN.md §8) and the settings store's new keys.
// Usage: fidenne-admin-rpc-tests <tests/contract dir>
#include "common/config.hpp"
#include "common/util.hpp"
#include "core/admin.hpp"
#include "core/admin_rpc.hpp"
#include "core/run_status.hpp"
#include "core/core.hpp"
#include "core/approval.hpp"
#include "core/authdb.hpp"
#include "core/server.hpp"
#include "core/settings.hpp"
#include "library/db.hpp"
#include "json.hpp"
#include "net/tls.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utime.h>
#include <vector>

using namespace fidenne;
using json = nlohmann::json;

static int g_fail = 0, g_pass = 0;
static void check(bool c, const std::string& what) {
    if (c) { ++g_pass; return; }
    ++g_fail;
    std::printf("FAIL %s\n", what.c_str());
}
#define CHECK(c) check((c), std::string(__FILE__ ":") + std::to_string(__LINE__) + " " #c)

namespace {

const char* OWNER = "cj5qbse1cv9eex70zn5s35jhf7";      // vectors: the owner (admin.devices.list)
const char* V1ADMIN = "mgv4j81g0p579gqhwpm80zhfsx";    // vectors: a v1 device, admin
const char* ADMIN = "7q7q7q7q7q7q7q7q7q7q7q7q7q";      // the calling admin in "as: admin" cases
const char* LISTENER = "8r8r8r8r8r8r8r8r8r8r8r8r8r";
const char* CORE_ID = "bc7fa23659e4f328c08dc2b7587fe092d545af5e06619964717411a32a305c42";

bool g_root = ::geteuid() == 0;   // root ignores file modes: the unreadable cases are skipped then

std::string make_dir() {
    std::error_code ec;
    std::string base = std::filesystem::canonical("/tmp", ec).string();
    if (ec) base = "/tmp";
    std::string t = base + "/fid-admin-XXXXXX";
    std::vector<char> b(t.begin(), t.end());
    b.push_back(0);
    char* d = ::mkdtemp(b.data());
    return d ? d : "";
}
void rm_rf(const std::string& d) {
    if (d.size() < 8) return;
    std::string c = "chmod -R u+rwx '" + d + "' 2>/dev/null; rm -rf '" + d + "'";
    if (std::system(c.c_str()) != 0) std::printf("note: cleanup of %s failed\n", d.c_str());
}
void mkd(const std::string& p) { mkdirs(p, 0755); }
void ln(const std::string& target, const std::string& link) {
    if (::symlink(target.c_str(), link.c_str()) != 0) std::printf("note: symlink %s failed\n", link.c_str());
}
void touch(const std::string& p, const std::string& data = "x") {
    write_file_atomic(p, reinterpret_cast<const uint8_t*>(data.data()), data.size(), 0644);
}
bool load(const std::string& p, json& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    std::stringstream ss;
    ss << f.rdbuf();
    out = json::parse(ss.str(), nullptr, false);
    return !out.is_discarded();
}
std::string slurp(const std::string& p) {
    auto b = read_file_bounded(p, 64u << 20);
    return b ? std::string(b->begin(), b->end()) : std::string("<none>");
}

bool is_id26(const std::string& s) {
    if (s.size() != 26) return false;
    for (char c : s) {
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z');
        if (!ok || c == 'i' || c == 'l' || c == 'o' || c == 'u') return false;
    }
    return true;
}

// Deep equality; with ids_wild two id26 strings always match (ids are HMACs of fixture paths).
bool same(const json& a, const json& b, bool ids_wild) {
    if (ids_wild && a.is_string() && b.is_string() && is_id26(a.get<std::string>()) && is_id26(b.get<std::string>())) return true;
    if (a.is_number() && b.is_number()) return a == b;
    if (a.type() != b.type()) return false;
    if (a.is_object()) {
        if (a.size() != b.size()) return false;
        for (auto& [k, v] : a.items()) if (!b.contains(k) || !same(v, b[k], ids_wild)) return false;
        return true;
    }
    if (a.is_array()) {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i) if (!same(a[i], b[i], ids_wild)) return false;
        return true;
    }
    return a == b;
}
// Same top-level keys; each value of the same kind (number / string / bool / array / object) or null on either side.
bool same_shape(const json& got, const json& want) {
    if (!got.is_object() || !want.is_object() || got.size() != want.size()) return false;
    for (auto& [k, w] : want.items()) {
        if (!got.contains(k)) return false;
        const json& g = got[k];
        if (g.is_null() || w.is_null()) continue;
        if (g.is_number() && w.is_number()) continue;
        if (g.type() != w.type()) return false;
        if (g.is_object() && !same_shape(g, w)) return false;
    }
    return true;
}

// ---------------------------------------------------------------- fakes
struct FakeFolders : FolderRoots {
    std::vector<FolderRoot> roots;
    bool locked = false, scan = false;
    std::vector<std::string> bases, walked, rbases;
    CandidateList cands;
    std::string next_root_id = "x526b920rcfx3f1175emk63mwa";
    std::string add_code, remove_code;   // forced refusals (busy: the settings file could not be written)
    std::vector<std::string> added;
    std::vector<bool> confined;          // the confine flag of each add (network true, socket false)
    std::vector<FolderRoot> list() override { return roots; }
    bool roots_locked() override { return locked; }
    std::vector<std::string> detection_bases() override { return bases; }
    std::vector<std::string> walked_bases() override { return walked; }
    std::vector<std::string> root_bases() override { return rbases; }
    CandidateList candidates(bool) override { return cands; }
    std::string add(const std::string& rp, bool confine, std::string& id, bool& started) override {
        if (!add_code.empty()) return add_code;
        confined.push_back(confine);
        FolderRoot r;
        r.root_id = id = next_root_id;
        r.path = rp;
        roots.push_back(r);
        added.push_back(rp);
        started = true;
        return "";
    }
    std::string remove(const std::string& id, int64_t& n) override {
        if (!remove_code.empty()) return remove_code;
        for (auto it = roots.begin(); it != roots.end(); ++it)
            if (it->root_id == id) { n = it->tracks; roots.erase(it); return ""; }
        return "not_found";
    }
    std::string rescan(const std::string&, bool, bool& started) override { started = !scan; return ""; }
    bool scanning() override { return scan; }
    bool set_rescan_interval_min(int) override { return true; }
};

struct FakeServer : ServerOps {
    std::vector<BoundAddress> addrs{{"192.0.2.10", "lan"}};
    int streams = 0;
    std::set<std::string> online;
    int sockets = 2;
    bool locked = false, open = false;
    int last_ttl = 0;
    Role last_role = Role::None;
    std::string diag_code;
    json diag_data = json::object();
    std::vector<std::string> closed;
    std::vector<std::string> told;   // publish and restrict_events, in the order of the calls
    void publish(const std::string& topic, const json& d) override {
        told.push_back(topic + " " + d.value("change", "") + " " + d.value("device_id", ""));
        CHECK(topic == "devices" && d.size() == 2);   // no name, nothing else
    }
    void restrict_events(const std::string& id) override { told.push_back("restrict " + id); }
    bool serving() override { return true; }
    int port() override { return 19420; }
    std::vector<BoundAddress> bound_addresses() override { return addrs; }
    int active_streams() override { return streams; }
    int active_transcodes() override { return 0; }
    std::set<std::string> online_devices() override { return online; }
    std::map<std::string, std::string> classes;
    std::map<std::string, std::string> online_device_classes() override { return classes; }
    int device_sockets(const std::string&) override { return sockets; }
    int close_device(const std::string& id) override { closed.push_back(id); return sockets; }
    std::string open_pairing(int ttl, Role role, std::string& code) override {
        if (locked) return "pairing_locked";
        code = "7KQ2MX4P9TRB";
        open = true; last_ttl = ttl; last_role = role;
        return "";
    }
    bool close_pairing() override { bool w = open; open = false; return w; }
    std::string issue_diag_ticket(const Caller&, json& d) override {
        if (!diag_code.empty()) return diag_code;
        d = diag_data;
        return "";
    }
};

struct FakeApprovals : PairingRequests {
    std::vector<PendingRequest> reqs;
    std::string approved_role;
    std::string approve_code;
    std::vector<PendingRequest> list() override { return reqs; }
    std::string approve(const std::string& id, Role role, std::string& device_id) override {
        if (!approve_code.empty()) return approve_code;
        for (auto& r : reqs) if (r.request_id == id) { device_id = "0dgtfzpvec85wvmz5jrd5b4xvr"; approved_role = role_name(role); return ""; }
        return "not_found";
    }
    std::string deny(const std::string& id) override {
        for (auto it = reqs.begin(); it != reqs.end(); ++it) if (it->request_id == id) { reqs.erase(it); return ""; }
        return "not_found";
    }
};

struct Fx {
    std::string dir;
    AuthDb auth;
    std::unique_ptr<SettingsStore> settings;
    FakeFolders folders;
    FakeServer server;
    FakeApprovals approvals;
    PairingRequests* approval_source = &approvals;
    std::unique_ptr<AdminRpc> rpc;
    std::vector<std::string> applied;
    std::set<std::string> restart_keys;
    // The Core's config folder: beside the test folders, never above them (a base inside the config
    // folder is no base, core-wire review L3). A test may set another one, then build() again.
    std::string cfg_dir;
    std::string host_type = "headless";
    bool damaged = false;               // what the daemon says about library.db
    std::function<json()> reporting;
    std::vector<std::string> kept;
    explicit Fx(std::set<std::string> restart = {}) : restart_keys(std::move(restart)) {
        dir = make_dir();
        mkd(dir + "/backups");
        cfg_dir = dir + "/config";
        mkd(cfg_dir);
        auth.open(dir + "/auth.db", dir + "/backups");
        Bytes pub{1, 2, 3};
        auth.add_device(OWNER, pub, "h", Role::Admin);   // the first device on an unclaimed Core: owner
        auth.add_device(V1ADMIN, pub, "h", Role::Admin);
        auth.add_device(ADMIN, pub, "h", Role::Admin);
        auth.add_device(LISTENER, pub, "h", Role::Listener);
        build();
    }
    void build() {
        std::vector<std::string> w;
        Config c = Config::from_env(&w);
        c.config_dir = dir;
        settings = std::make_unique<SettingsStore>(dir + "/settings.json", c);
        settings->load();
        AdminEnv e;
        e.auth = &auth; e.settings = settings.get(); e.folders = &folders; e.server = &server; e.approvals = approval_source;
        e.core_id = CORE_ID; e.host_type = host_type; e.config_dir = cfg_dir;
        e.backup_dir = dir + "/backups";
        e.secret = Bytes(32, 7); e.started_ms = now_unix_ms() - 5400 * 1000; e.library_schema = kLibrarySchemaVersion;
        e.restart_keys = restart_keys;
        e.library_damaged = [this] { return damaged; };
        e.reporting = reporting;
        e.library_kept_backups = kept;
        e.apply_settings = [this](const std::vector<std::string>& k) { applied = k; };
        rpc = std::make_unique<AdminRpc>(e);
    }
    ~Fx() { rm_rf(dir); }
    Caller as(const std::string& who) const {
        Caller c;
        c.sid = 1; c.session_gen = 1;
        if (who == "owner") { c.device_id = OWNER; c.role = Role::Owner; }
        else if (who == "admin") { c.device_id = ADMIN; c.role = Role::Admin; }
        else if (who == "listener") { c.device_id = LISTENER; c.role = Role::Listener; }
        return c;
    }
    AdminReply call(const std::string& who, const std::string& cmd, const json& args) { return rpc->handle(as(who), cmd, args); }
    // dir_id of a child (by label) of a browse reply.
    static std::string child(const AdminReply& r, const std::string& label) {
        if (r.result != "ok") return "";
        for (auto& d : r.data["dirs"]) if (d.value("label", "") == label) return d.value("dir_id", "");
        return "";
    }
    // A detection base named "nas" with volume1/{music,flac} and an outside folder beside it.
    std::string nas() {
        std::string b = dir + "/fs/nas";
        mkd(b + "/volume1/music");
        mkd(b + "/volume1/flac");
        mkd(dir + "/fs/outside/private");
        folders.bases = {b};
        folders.walked = {b};   // a walked base, like /nas: the base itself is not addable
        return b;
    }
};

FolderRoot root(const std::string& id, const std::string& path, const std::string& state = "online", int64_t tracks = 0) {
    FolderRoot r;
    r.root_id = id; r.path = path; r.state = state; r.tracks = tracks;
    return r;
}

bool in_list(const json& a, const char* s) {
    for (auto& x : a) if (x == s) return true;
    return false;
}

// Rewrites id arguments of a vector case to fixture ids.
json with(json args, const char* k, const std::string& v) { args[k] = v; return args; }

// ---------------------------------------------------------------- vector-driven cases
struct Outcome {
    AdminReply r;
    int mode = 0;             // 0: data equal (ids wild), 1: same shape, 2: data not compared
    bool ran = true;          // false: no scenario (fails), or skipped with a reason
    std::string skip;         // non-empty: skipped (reason printed)
};

Outcome run_case(const json& cs) {
    Outcome o;
    std::string w = cs.value("word", ""), as = cs.value("as", ""), res = cs.value("result", ""), code = cs.value("code", "");
    std::string note = cs.value("note", "");
    json args = cs.contains("args") ? cs["args"] : json::object();
    std::string key = res == "refused" ? code : res;
    Fx fx;
    auto run = [&](const json& a, const std::string& who) { o.r = fx.call(who, w, a); };

    if (as == "unauth") { o.ran = false; o.skip = "pre-auth plane (session.cpp): covered by the live admin script"; return o; }
    if (key == "forbidden" && as == "listener") { run(args, as); return o; }   // §5.2 step 3, no state needed

    if (w == "admin.status") { run(args, as); o.mode = 1; return o; }
    if (w == "admin.health") { fx.folders.roots = {root("0ggjpnsdearrp7xe8yxbxnq4p6", "/x/music")}; run(args, as); o.mode = 1; return o; }
    if (w == "admin.folders.list") {
        FolderRoot r = root("0ggjpnsdearrp7xe8yxbxnq4p6", "/nas/volume1/music", "online", 10234);
        r.last_scan_ms = 1766300000000; r.auto_added = true;
        FolderRoot drive = root("1ggjpnsdearrp7xe8yxbxnq4p6", "/nas/volume1/drive", "offline", 0);
        drive.reason = "unreachable";
        fx.folders.roots = {r, drive};
        run(args, as);
        return o;
    }
    if (w == "admin.folders.candidates") {
        if (key == "locked") {
            fx.host_type = "app"; fx.folders.locked = true; fx.build();
            run(args, as);
            return o;
        }
        std::string b = fx.nas();
        FolderCandidate c; c.path = b + "/volume1/flac"; c.est_tracks = 820; c.readable = true;
        fx.folders.cands.items = {c}; fx.folders.cands.detecting = true;
        if (key == "rate_limited") run(args, as);   // the first refresh; the vector case is the second one
        run(args, as);
        return o;
    }
    if (w == "admin.folders.browse") {
        if (key == "locked") {
            fx.host_type = "app"; fx.folders.locked = true; fx.build();
            run(args, as);
            return o;
        }
        std::string b = fx.nas();
        if (key == "ok" && note.rfind("two detection bases", 0) == 0) {
            std::string media = fx.dir + "/fs/media";
            mkd(media);
            fx.folders.bases = {b, media};
            fx.folders.walked = {b, media};
            if (!args.contains("dir_id")) { run(args, as); return o; }
            AdminReply top = fx.call(as, w, json::object());
            run(with(args, "dir_id", Fx::child(top, "nas")), as);
            return o;
        }
        if (key == "ok" && args.contains("dir_id")) {   // volume1 with a music folder below it
            mkd(b + "/volume1/.hidden");
            fx.folders.roots = {root("x526b920rcfx3f1175emk63mwa", b + "/volume1/music")};
            AdminReply top = fx.call(as, w, json::object());
            run(with(args, "dir_id", Fx::child(top, "volume1")), as);
            return o;
        }
        if (key == "ok") { mkd(b + "/volume1/.hidden"); run(args, as); return o; }
        if (key == "not_found") { run(args, as); return o; }
        AdminReply top = fx.call(as, w, json::object());
        std::string vol = Fx::child(top, "volume1");
        if (key == "unreadable") {
            if (g_root) { o.ran = false; o.skip = "running as root"; return o; }
            ::chmod((b + "/volume1").c_str(), 0);
            run(with(args, "dir_id", vol), as);
            return o;
        }
        if (key == "outside_base") {   // "symlink now resolves outside the base"
            mkd(b + "/inside");
            ln(b + "/inside", b + "/link");
            top = fx.call(as, w, json::object());
            std::string link = Fx::child(top, "link");
            CHECK(!link.empty());
            ::unlink((b + "/link").c_str());
            ln(fx.dir + "/fs/outside", b + "/link");
            run(with(args, "dir_id", link), as);
            return o;
        }
    }
    if (w == "admin.folders.add") {
        std::string b = fx.nas();
        if (key == "ok" && args.contains("cand_id")) {
            FolderCandidate c; c.path = b + "/volume1/flac";
            fx.folders.cands.items = {c};
            AdminReply cl = fx.call(as, "admin.folders.candidates", json::object());
            std::string id = cl.data["candidates"][0].value("cand_id", "");
            run(with(args, "cand_id", id), as);
            CHECK(fx.folders.added.size() == 1 && fx.folders.added[0] == b + "/volume1/flac");
            CHECK(fx.folders.confined == std::vector<bool>{true});   // a network add stays under the bases
            return o;
        }
        AdminReply top = fx.call(as, "admin.folders.browse", json::object());
        std::string vol = Fx::child(top, "volume1");
        if (key == "ok") { fx.folders.next_root_id = "a70dveaxae78pdz72ykg148dqd"; run(with(args, "dir_id", vol), as); return o; }
        if (key == "not_found") { run(args, as); return o; }   // an id this Core never showed
        if (key == "outside_base" && note.find("detection base itself") != std::string::npos) {
            run(with(args, "dir_id", top.data.value("dir_id", "")), as);
            CHECK(fx.folders.added.empty());
            return o;
        }
        if (key == "busy") { fx.folders.add_code = "busy"; run(with(args, "dir_id", vol), as); return o; }
        if (key == "unsupported") {   // a folder name that is not UTF-8
            if (::mkdir((b + "/caf\xE9").c_str(), 0755) != 0) { o.ran = false; o.skip = "this file system refuses names that are not UTF-8"; return o; }
            top = fx.call(as, "admin.folders.browse", json::object());
            run(with(args, "dir_id", Fx::child(top, "caf\xE9")), as);
            CHECK(fx.folders.added.empty());
            return o;
        }
        if (key == "exists") { fx.folders.roots = {root("x526b920rcfx3f1175emk63mwa", b + "/volume1")}; run(with(args, "dir_id", vol), as); return o; }
        if (key == "overlaps") { fx.folders.roots = {root("x526b920rcfx3f1175emk63mwa", b + "/volume1/music")}; run(with(args, "dir_id", vol), as); return o; }
        if (key == "unreadable") {
            if (g_root) { o.ran = false; o.skip = "running as root"; return o; }
            ::chmod((b + "/volume1").c_str(), 0);
            run(with(args, "dir_id", vol), as);
            return o;
        }
        if (key == "outside_base") {
            mkd(b + "/inside");
            ln(b + "/inside", b + "/link");
            top = fx.call(as, "admin.folders.browse", json::object());
            std::string link = Fx::child(top, "link");
            ::unlink((b + "/link").c_str());
            ln(fx.dir + "/fs/outside", b + "/link");
            run(with(args, "dir_id", link), as);
            CHECK(fx.folders.added.empty());
            return o;
        }
        if (key == "limit") {
            for (int i = 0; i < kMaxFolders; ++i) fx.folders.roots.push_back(root("r" + std::to_string(i), "/elsewhere/r" + std::to_string(i)));
            run(with(args, "dir_id", vol), as);
            return o;
        }
        if (key == "locked") { fx.folders.locked = true; run(with(args, "dir_id", vol), as); return o; }
    }
    if (w == "admin.folders.remove") {
        FolderRoot env_root = root("0ggjpnsdearrp7xe8yxbxnq4p6", "/nas/volume1/music");
        env_root.locked = true;
        fx.folders.roots = {env_root, root("x526b920rcfx3f1175emk63mwa", "/nas/volume1/flac", "online", 820)};
        if (key == "busy") fx.folders.remove_code = "busy";
        run(args, as);
        if (key == "ok") CHECK(fx.folders.roots.size() == 1);
        return o;
    }
    if (w == "admin.rescan") {
        fx.folders.roots = {root("0ggjpnsdearrp7xe8yxbxnq4p6", "/nas/volume1/music", key == "offline" ? "offline" : "online")};
        if (note == "already scanning") fx.folders.scan = true;
        run(args, as);
        return o;
    }
    if (w == "admin.devices.list") {
        // The vector lists the owner and one v1 admin: drop the other fixture devices, set the stored values.
        fx.auth.revoke(ADMIN); fx.auth.revoke(LISTENER);
        {
            Db raw;
            raw.open(fx.dir + "/auth.db", false);
            raw.exec("UPDATE paired_devices SET created_at=1766000000, last_seen_at=1766300000, name='Living room Mac', platform='macos' "
                     "WHERE device_id='cj5qbse1cv9eex70zn5s35jhf7'");
            raw.exec("UPDATE paired_devices SET created_at=1765000000, last_seen_at=0 WHERE device_id='mgv4j81g0p579gqhwpm80zhfsx'");
            raw.close();
        }
        fx.server.online = {OWNER};
        fx.server.classes = {{OWNER, "lan"}};
        run(args, as);
        return o;
    }
    // Write failures (contract ask 2): the auth.db write of the word fails, nothing changes.
    struct FaultGuard {
        explicit FaultGuard(const char* op) { if (op) AuthDb::write_fault_hook() = [op](const char* x) { return std::strcmp(x, op) == 0; }; }
        ~FaultGuard() { AuthDb::write_fault_hook() = nullptr; }
    };
    if (w == "admin.devices.rename") {
        FaultGuard fg(key == "busy" ? "rename" : nullptr);
        run(args, as);
        if (key == "busy") { CHECK(!fx.auth.device(V1ADMIN)->name); return o; }
        if (key == "ok") CHECK(fx.auth.device(V1ADMIN)->name == args["name"].get<std::string>());
        return o;
    }
    if (w == "admin.devices.set_role") {
        FaultGuard fg(key == "busy" ? "set_role" : nullptr);
        run(args, as);
        if (key == "busy") CHECK(fx.auth.device(V1ADMIN)->role == Role::Admin);
        if (key == "ok" && args["device_id"] == ADMIN) CHECK(fx.auth.device(ADMIN)->role == Role::Listener);   // lowered itself
        if (key == "ok" && args["role"] == "owner") {
            CHECK(fx.auth.device(V1ADMIN)->role == Role::Owner);
            CHECK(fx.auth.device(OWNER)->role == Role::Admin);   // same transaction (§5.1)
        }
        if (key == "forbidden") CHECK(fx.auth.device(OWNER)->role == Role::Owner);
        return o;
    }
    if (w == "admin.devices.revoke") {
        FaultGuard fg(key == "busy" ? "revoke" : nullptr);
        run(args, as);
        if (key == "busy") { CHECK(fx.auth.device(V1ADMIN)->revoked_at == 0); CHECK(fx.server.closed == std::vector<std::string>{V1ADMIN}); return o; }
        if (key == "ok") { CHECK(fx.auth.device(V1ADMIN)->revoked_at != 0); CHECK(fx.server.closed == std::vector<std::string>{V1ADMIN}); }
        if (key == "forbidden") CHECK(fx.auth.device(OWNER)->revoked_at == 0);
        return o;
    }
    if (w == "admin.pairing.open") {
        if (key == "pairing_locked") fx.server.locked = true;
        if (as == "owner") fx.server.addrs = {{"192.0.2.10", "lan"}, {"2001:db8::10", "lan"}};
        else fx.server.addrs = {{"192.0.2.10", "lan"}, {"100.100.1.1", "tailscale"}};   // no Tailscale address in the code QR
        run(args, as);
        if (key == "ok") { CHECK(fx.server.last_ttl == 120); CHECK(fx.server.last_role == Role::Listener); }
        return o;
    }
    if (w == "admin.pairing.close") { fx.server.open = true; run(args, as); return o; }
    if (w == "admin.pairing.requests" || w == "admin.pairing.approve" || w == "admin.pairing.deny") {
        PendingRequest p;
        p.request_id = "fk2gkm41wed9h22qsf6fg959qd"; p.name = "Galaxy S26"; p.platform = "android"; p.sas = "064104";
        p.peer_class = "tailscale"; p.expires_in_sec = 87;
        fx.approvals.reqs = {p};
        if (w == "admin.pairing.approve" && key == "busy") fx.approvals.approve_code = "busy";
        run(args, as);
        if (w == "admin.pairing.approve" && key == "ok") CHECK(fx.approvals.approved_role == (args.contains("role") ? "admin" : "listener"));
        return o;
    }
    if (w == "admin.settings.get") {
        ::setenv("FIDENNE_MAX_STREAMS", "4", 1);
        fx.build();
        ::unsetenv("FIDENNE_MAX_STREAMS");
        fx.settings->set_name("FIDENNE Core (NAS)");
        run(args, as);
        if (args.empty()) { o.mode = 2; CHECK(o.r.data["values"].size() == 8); }
        return o;
    }
    if (w == "admin.settings.set") {
        if (key == "locked") { ::setenv("FIDENNE_MAX_STREAMS", "4", 1); fx.build(); ::unsetenv("FIDENNE_MAX_STREAMS"); }
        if (key == "busy") { rm_rf(fx.dir + "/settings.json"); ::mkdir((fx.dir + "/settings.json").c_str(), 0700); }   // the rename fails
        std::string before = slurp(fx.dir + "/settings.json");
        Caller c = fx.as(as);
        if (key == "self_lockout") c.over_tailscale = true;
        o.r = fx.rpc->handle(c, w, args);
        if (key != "ok") { CHECK(slurp(fx.dir + "/settings.json") == before); CHECK(fx.applied.empty()); }
        else {
            CHECK(fx.applied == o.r.data["applied"].get<std::vector<std::string>>());
            SettingsStore again(fx.dir + "/settings.json", Config{});
            again.load();
            if (args["values"].contains("name")) CHECK(again.effective().name == args["values"]["name"].get<std::string>());
        }
        return o;
    }
    if (w == "admin.diag.export") {
        if (key == "busy" || key == "busy_stream") fx.server.diag_code = key;
        fx.server.diag_data = cs.contains("data") ? cs["data"] : json::object();
        run(args, as);
        return o;
    }
    if (w == "admin.backup.status") {
        std::string b = fx.dir + "/backups";
        for (int i = 0; i < 7; ++i) {
            char n[64];
            std::snprintf(n, sizeof n, "/library-%013d.db", i);
            touch(b + n);
            utimbuf t{1766300000, 1766300000};
            ::utime((b + n).c_str(), &t);
            std::snprintf(n, sizeof n, "/auth-%013d.db", i);
            touch(b + n);
            ::utime((b + n).c_str(), &t);
        }
        run(args, as);
        return o;
    }
    if (w == "device.forget") {
        FaultGuard fg(key == "busy" ? "revoke" : nullptr);
        run(args, as);
        if (key == "busy") { CHECK(o.r.close_caller_after); CHECK(fx.auth.device(fx.as(as).device_id)->revoked_at == 0); return o; }
        if (key == "ok") {
            std::string me = fx.as(as).device_id;
            CHECK(o.r.close_caller_after);
            CHECK(fx.auth.device(me)->revoked_at != 0);
        }
        if (key == "forbidden") CHECK(fx.auth.device(OWNER)->revoked_at == 0);
        return o;
    }
    o.ran = false;
    return o;
}

void vector_cases(const json& words, const json& messages) {
    std::set<std::string> admin_words;
    for (auto& wd : words["words"])
        if (wd.value("feature", "") == "admin.1" && wd.value("plane", "") == "session") admin_words.insert(wd.value("name", ""));
    int ran = 0, skipped = 0, schema = 0;
    std::map<std::string, std::set<std::string>> seen;   // word -> results/codes exercised
    for (auto& cs : messages["cases"]) {
        std::string w = cs.value("word", "");
        if (!admin_words.count(w)) continue;
        std::string tag = w + " as " + cs.value("as", "") + " -> " + cs.value("result", "") + " " + cs.value("code", "") +
                          (cs.contains("note") ? " (" + cs.value("note", "") + ")" : "");
        json args = cs.contains("args") ? cs["args"] : json::object();
        if (cs.value("schema_violation", false)) {
            check(!AdminRpc::args_ok(w, args), "schema case passes the schema: " + tag);
            ++schema;
            seen[w].insert("bad_request");
            continue;
        }
        check(AdminRpc::args_ok(w, args), "valid case fails the schema: " + tag);
        Outcome o = run_case(cs);
        if (!o.skip.empty()) { std::printf("skip %s: %s\n", tag.c_str(), o.skip.c_str()); ++skipped; continue; }
        if (!o.ran) { check(false, "no scenario for " + tag); continue; }
        ++ran;
        std::string want = cs.value("result", "");
        check(o.r.result == want, tag + ": result " + o.r.result + " " + o.r.code);
        if (want == "refused") check(o.r.code == cs.value("code", ""), tag + ": code " + o.r.code);
        else if (o.mode == 0) check(same(o.r.data, cs["data"], true), tag + ": data " + o.r.data.dump() + " vs " + cs["data"].dump());
        else if (o.mode == 1) check(same_shape(o.r.data, cs["data"]), tag + ": shape " + o.r.data.dump());
        seen[w].insert(want == "refused" ? cs.value("code", "") : want);
    }
    // Every word has an ok and a forbidden case, and every word-specific refusal was exercised.
    for (auto& w : admin_words) {
        check(seen[w].count("forbidden") == 1, w + ": forbidden exercised");
        check(seen[w].count("ok") + seen[w].count("accepted") >= 1, w + ": ok exercised");
        for (auto& wd : words["words"])
            if (wd.value("name", "") == w)
                for (auto& rc : wd["refusals"]) {
                    std::string c = rc.get<std::string>();
                    bool needs_unreadable_mode = c == "unreadable" && g_root;
                    if (!needs_unreadable_mode) check(seen[w].count(c) == 1, w + ": refusal " + c + " exercised");
                }
    }
    std::printf("vector cases: %d run, %d schema, %d skipped\n", ran, schema, skipped);
}

// ---------------------------------------------------------------- word table parity
void table_parity(const json& words) {
    int n = 0;
    for (auto& wd : words["words"]) {
        if (wd.value("feature", "") != "admin.1" || wd.value("plane", "") != "session") {
            check(!AdminRpc::knows(wd.value("name", "")), "not an admin.1 session word: " + wd.value("name", ""));
            continue;
        }
        ++n;
        std::string name = wd.value("name", "");
        json mine = AdminRpc::spec(name);
        check(mine.is_object(), "word in table: " + name);
        if (!mine.is_object()) continue;
        check(mine["min_role"] == wd["min_role"], "min_role: " + name);
        check(mine["args"] == wd["args"], "args: " + name);
        check(mine.contains("one_of") == wd.contains("one_of") && (!wd.contains("one_of") || mine["one_of"] == wd["one_of"]), "one_of: " + name);
        check(AdminRpc::min_role(name) == role_from_name(wd.value("min_role", "")).value_or(Role::None), "min_role enum: " + name);
    }
    check(int(AdminRpc::words().size()) == n, "table size " + std::to_string(AdminRpc::words().size()) + " == " + std::to_string(n));
    check(AdminRpc::settings_spec() == words["settings"], "settings spec equals words.json settings");
}

void format_cases(const json& pv) {
    for (auto& f : pv["format_cases"]) {
        std::string fmt = f.value("format", ""), v = f.value("value", "");
        bool want = f.value("valid", false);
        if (fmt == "name") check(AdminRpc::valid_name(v) == want, "name format: " + json(v).dump());
        if (fmt == "core_name") check(AdminRpc::valid_core_name(v) == want, "core_name format: " + json(v).dump());
    }
}

// ---------------------------------------------------------------- auth.db migration
const char* kV1Schema = R"SQL(
CREATE TABLE schema_meta (k TEXT PRIMARY KEY, v TEXT NOT NULL);
INSERT INTO schema_meta(k, v) VALUES ('schema_version', '1');
CREATE TABLE server_identity (
  id INTEGER PRIMARY KEY CHECK (id = 1), core_id TEXT NOT NULL, p256_priv_pem TEXT NOT NULL, p256_pub_fp TEXT NOT NULL,
  core_secret BLOB NOT NULL, serve_enabled INTEGER NOT NULL DEFAULT 0, created_at INTEGER NOT NULL);
CREATE TABLE paired_devices (
  device_id TEXT PRIMARY KEY, device_pub BLOB NOT NULL, device_pub_fp TEXT NOT NULL, token_hash TEXT NOT NULL,
  session_gen INTEGER NOT NULL DEFAULT 0, created_at INTEGER NOT NULL, last_seen_at INTEGER NOT NULL DEFAULT 0,
  revoked_at INTEGER NOT NULL DEFAULT 0);
CREATE TABLE pairing_state (id INTEGER PRIMARY KEY CHECK (id = 1), fail_count INTEGER NOT NULL DEFAULT 0,
  locked_until INTEGER NOT NULL DEFAULT 0);
INSERT INTO pairing_state(id, fail_count, locked_until) VALUES (1, 2, 0);
INSERT INTO paired_devices VALUES ('dev0000000000000000000000a', X'0102', 'fpa', 'hasha', 5, 10, 100, 0);
INSERT INTO paired_devices VALUES ('dev0000000000000000000000b', X'0304', 'fpb', 'hashb', 7, 20, 300, 0);
INSERT INTO paired_devices VALUES ('dev0000000000000000000000c', X'0506', 'fpc', 'hashc', 9, 15, 300, 0);
INSERT INTO paired_devices VALUES ('dev0000000000000000000000d', X'0708', 'fpd', '', 1, 5, 999, 500);
)SQL";

std::string make_v1(const std::string& dir, bool with_devices = true) {
    std::string p = dir + "/auth.db";
    Db d;
    d.open(p, true);
    configure_connection(d);
    std::string sql = kV1Schema;
    if (!with_devices) sql = sql.substr(0, sql.find("INSERT INTO paired_devices"));
    d.exec(sql.c_str());
    d.close();
    return p;
}
std::string v1_version(const std::string& p) {
    Db d;
    if (!d.open(p, false)) return "?";
    Stmt s = d.prep("SELECT v FROM schema_meta WHERE k='schema_version'");
    return s && s.step() ? s.text(0) : "?";
}
bool has_column(const std::string& p, const char* col) {
    Db d;
    d.open(p, false);
    Stmt s = d.prep("SELECT count(*) FROM pragma_table_info('paired_devices') WHERE name=?1");
    s.bind(1, col);
    return s.step() && s.i64(0) == 1;
}
int count_files(const std::string& dir, const std::string& prefix) {
    int n = 0;
    std::string c = "ls '" + dir + "' 2>/dev/null";
    FILE* f = ::popen(c.c_str(), "r");
    char line[512];
    while (f && std::fgets(line, sizeof line, f)) if (std::string(line).rfind(prefix, 0) == 0) ++n;
    if (f) ::pclose(f);
    return n;
}

void migration() {
    {   // v1 -> v2: roles by the §5.1 rule, nothing lost, backup first
        std::string dir = make_dir();
        std::string p = make_v1(dir);
        AuthDb a;
        AuthOpenReport rep;
        CHECK(a.open(p, dir + "/backups", &rep));
        CHECK(rep.outcome == "migrated" && rep.from_version == 1);
        CHECK(!rep.backup_path.empty() && v1_version(rep.backup_path) == "1");
        CHECK(!has_column(rep.backup_path, "role"));   // the backup is the untouched v1 file
        CHECK(a.schema_version() == 2 && v1_version(p) == "2");
        auto A = a.device("dev0000000000000000000000a"), B = a.device("dev0000000000000000000000b"),
             C = a.device("dev0000000000000000000000c"), D = a.device("dev0000000000000000000000d");
        CHECK(A && B && C && D);
        // B and C share the highest last_seen_at (300); C was paired first (15 < 20): C is the owner.
        CHECK(C->role == Role::Owner);
        CHECK(B->role == Role::Admin && A->role == Role::Admin);
        CHECK(D->role == Role::Listener && D->revoked_at == 500);   // revoked stays revoked, listener
        CHECK(A->token_hash == "hasha" && A->session_gen == 5 && A->created_at == 10 && A->last_seen_at == 100 && A->device_pub == Bytes({1, 2}));
        CHECK(!A->name && !A->platform);
        CHECK(a.devices().size() == 4);
        int fc = 0; int64_t lu = 0;
        a.get_pairing_state(fc, lu);
        // C-05 §4: auth.db open resets pairing_state to (0, 0), so a downgraded older Core finds no stale lock.
        CHECK(fc == 0 && lu == 0);
        CHECK(a.has_active_owner());
        // At most one unrevoked owner, enforced by the database itself.
        {
            Db raw;
            raw.open(p, false);
            CHECK(!raw.exec("UPDATE paired_devices SET role='owner' WHERE device_id='dev0000000000000000000000a'"));
        }
        rm_rf(dir);
    }
    {   // idempotent: a second open neither migrates nor backs up again
        std::string dir = make_dir();
        std::string p = make_v1(dir);
        { AuthDb a; CHECK(a.open(p, dir + "/backups")); }
        AuthDb b;
        AuthOpenReport rep;
        CHECK(b.open(p, dir + "/backups", &rep));
        CHECK(rep.outcome == "ok" && rep.backup_path.empty());
        CHECK(count_files(dir + "/backups", "auth-v1-premigration-") == 1);
        CHECK(b.device("dev0000000000000000000000c")->role == Role::Owner);
        rm_rf(dir);
    }
    {   // crash safety 1: a failure before commit rolls back; the next start migrates
        std::string dir = make_dir();
        std::string p = make_v1(dir);
        for (int step = 1; step <= 8; ++step) {
            AuthDb::migration_hook() = [step](int s) { return s != step; };
            AuthDb a;
            check(!a.open(p, dir + "/backups"), "migration aborted at step " + std::to_string(step));
            check(v1_version(p) == "1" && !has_column(p, "role"), "still v1 after abort at step " + std::to_string(step));
        }
        AuthDb::migration_hook() = nullptr;
        AuthDb a;
        AuthOpenReport rep;
        CHECK(a.open(p, dir + "/backups", &rep) && rep.outcome == "migrated");
        CHECK(a.device("dev0000000000000000000000c")->role == Role::Owner);
        rm_rf(dir);
    }
    {   // crash safety 2: the process dies in the middle of the migration transaction
        std::string dir = make_dir();
        std::string p = make_v1(dir);
        pid_t pid = ::fork();
        if (pid == 0) {
            AuthDb::migration_hook() = [](int s) { if (s == 5) ::_exit(9); return true; };
            AuthDb a;
            a.open(p, dir + "/backups");
            ::_exit(0);
        }
        int st = 0;
        ::waitpid(pid, &st, 0);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 9);
        CHECK(v1_version(p) == "1" && !has_column(p, "role"));
        AuthDb a;
        AuthOpenReport rep;
        CHECK(a.open(p, dir + "/backups", &rep) && rep.outcome == "migrated");
        CHECK(a.devices().size() == 4 && a.device("dev0000000000000000000000c")->role == Role::Owner);
        rm_rf(dir);
    }
    {   // a v1 file without devices migrates unclaimed; the first new device becomes the owner
        std::string dir = make_dir();
        std::string p = make_v1(dir, false);
        AuthDb a;
        CHECK(a.open(p, dir + "/backups"));
        CHECK(!a.has_active_owner());
        Role r = Role::None;
        CHECK(a.add_device("new0000000000000000000000a", Bytes{9}, "t", Role::Listener, std::string("Phone"), std::string("android"), &r));
        CHECK(r == Role::Owner);
        CHECK(a.add_device("new0000000000000000000000b", Bytes{9}, "t", Role::Listener, std::nullopt, std::nullopt, &r));
        CHECK(r == Role::Listener);
        CHECK(a.add_device("new0000000000000000000000c", Bytes{9}, "t", Role::Owner, std::nullopt, std::nullopt, &r));
        CHECK(r == Role::Admin);   // owner only through a claim or a transfer
        CHECK(a.device("new0000000000000000000000a")->name == std::string("Phone"));
        std::string prev;
        CHECK(a.make_owner("new0000000000000000000000b", "", &prev) == DbResult::Ok && prev == "new0000000000000000000000a");
        CHECK(a.device("new0000000000000000000000a")->role == Role::Admin && a.device("new0000000000000000000000b")->role == Role::Owner);
        CHECK(a.set_role("new0000000000000000000000b", Role::Listener) == DbResult::Forbidden);   // never the owner row
        // Review M1: the owner guard is part of the revoke statement itself.
        CHECK(a.revoke("new0000000000000000000000b") == DbResult::Forbidden && a.has_active_owner());
        CHECK(a.revoke("new0000000000000000000000a") == DbResult::Ok);
        CHECK(a.revoke("new0000000000000000000000a") == DbResult::NotFound);   // already revoked
        CHECK(a.revoke("nobody") == DbResult::NotFound);
        // Review L2: a transfer by a device that is no longer the owner is refused inside the transaction.
        CHECK(a.make_owner("new0000000000000000000000c", "new0000000000000000000000a") == DbResult::Forbidden);
        CHECK(a.device("new0000000000000000000000b")->role == Role::Owner);
        CHECK(a.rename("new0000000000000000000000b", "Owner phone") == DbResult::Ok);   // the owner can be renamed
        CHECK(a.rename("nobody", "x") == DbResult::NotFound);
        rm_rf(dir);
    }
    {   // newer version: fail closed, file untouched
        std::string dir = make_dir();
        std::string p = make_v1(dir);
        { Db raw; raw.open(p, false); raw.exec("UPDATE schema_meta SET v='3' WHERE k='schema_version'"); raw.exec("PRAGMA wal_checkpoint(TRUNCATE)"); }
        std::string before = slurp(p);
        AuthDb a;
        CHECK(!a.open(p, dir + "/backups"));
        CHECK(slurp(p) == before);
        CHECK(count_files(dir + "/backups", "auth-") == 0);
        rm_rf(dir);
    }
    {   // unreadable version value: fail closed
        std::string dir = make_dir();
        std::string p = make_v1(dir);
        { Db raw; raw.open(p, false); raw.exec("UPDATE schema_meta SET v='two' WHERE k='schema_version'"); }
        AuthDb a;
        CHECK(!a.open(p, dir + "/backups"));
        rm_rf(dir);
    }
    {   // corrupt file: fail closed, never replaced
        std::string dir = make_dir();
        std::string p = dir + "/auth.db";
        std::string junk(8192, '\x5a');
        touch(p, junk);
        AuthDb a;
        CHECK(!a.open(p, dir + "/backups"));
        CHECK(slurp(p) == junk);
        rm_rf(dir);
    }
    {   // no backup possible: no migration (fail closed), the file stays v1
        std::string dir = make_dir();
        std::string p = make_v1(dir);
        touch(dir + "/notadir");
        AuthDb a;
        CHECK(!a.open(p, dir + "/notadir"));
        CHECK(v1_version(p) == "1" && !has_column(p, "role"));
        rm_rf(dir);
    }
    {   // fresh file: created as v2
        std::string dir = make_dir();
        AuthDb a;
        AuthOpenReport rep;
        CHECK(a.open(dir + "/auth.db", dir + "/backups", &rep) && rep.outcome == "created" && a.schema_version() == 2);
        CHECK(has_column(dir + "/auth.db", "role") && has_column(dir + "/auth.db", "platform"));
        rm_rf(dir);
    }
}

// ---------------------------------------------------------------- browse confinement
void browse() {
    Fx fx;
    std::string b = fx.nas();
    touch(b + "/volume1/music/secret-song-title.flac");
    touch(b + "/volume1/music/b.mp3");
    touch(b + "/volume1/music/cover.jpg");
    ln(fx.dir + "/fs/outside", b + "/escape");      // points outside: never listed
    ln(b + "/volume1", b + "/alias");               // points inside: listed
    ln("/etc", b + "/volume1/etc");
    AdminReply top = fx.call("admin", "admin.folders.browse", json::object());
    CHECK(top.result == "ok" && top.data["parent_id"].is_null() && top.data["label"] == "nas");
    CHECK(Fx::child(top, "escape").empty());
    CHECK(!Fx::child(top, "alias").empty() && !Fx::child(top, "volume1").empty());
    std::string vol = Fx::child(top, "volume1");
    AdminReply v = fx.call("admin", "admin.folders.browse", {{"dir_id", vol}});
    CHECK(v.result == "ok" && v.data["parent_id"] == top.data["dir_id"]);
    CHECK(Fx::child(v, "etc").empty());
    std::string music = Fx::child(v, "music");
    for (auto& d : v.data["dirs"]) if (d["label"] == "music") CHECK(d["audio_files"] == 2 && d["has_subdirs"] == false);
    AdminReply m = fx.call("admin", "admin.folders.browse", {{"dir_id", music}});
    {   // G1: crumbs from the base, the folder's own audio count, what can be added
        CHECK(top.data["addable"] == false && top.data["crumbs"].size() == 1 && top.data["crumbs"][0]["label"] == "nas");
        CHECK(top.data["crumbs"][0]["dir_id"] == top.data["dir_id"]);
        CHECK(m.result == "ok" && m.data["audio_files"] == 2 && m.data["addable"] == true && m.data["parent_id"] == vol);
        json cr = m.data["crumbs"];
        CHECK(cr.size() == 3 && cr[0]["label"] == "nas" && cr[1]["label"] == "volume1" && cr[2]["label"] == "music");
        CHECK(cr[1]["dir_id"] == vol && cr[2]["dir_id"] == music);
        AdminReply via = fx.call("admin", "admin.folders.browse", {{"dir_id", cr[0]["dir_id"]}});   // a crumb can be browsed
        CHECK(via.result == "ok" && via.data["dir_id"] == top.data["dir_id"]);
        for (auto& d : v.data["dirs"])
            CHECK(d["root_id"].is_null() && d["inside_root"] == false && d["contains_root"] == false && d["addable"] == true);
        // A music folder at volume1/music: its own row, its parent and anything below it are dimmed.
        fx.folders.roots = {root("x526b920rcfx3f1175emk63mwa", b + "/volume1/music")};
        mkd(b + "/volume1/music/cd1");
        AdminReply v2 = fx.call("admin", "admin.folders.browse", {{"dir_id", vol}});
        for (auto& d : v2.data["dirs"]) {
            if (d["label"] == "music") CHECK(d["root_id"] == "x526b920rcfx3f1175emk63mwa" && d["addable"] == false && d["has_subdirs"] == true);
            if (d["label"] == "flac") CHECK(d["root_id"].is_null() && d["addable"] == true);
        }
        CHECK(v2.data["addable"] == false);   // volume1 holds a music folder (overlaps)
        AdminReply t2 = fx.call("admin", "admin.folders.browse", json::object());
        for (auto& d : t2.data["dirs"]) if (d["label"] == "volume1") CHECK(d["contains_root"] == true && d["addable"] == false);
        AdminReply m2 = fx.call("admin", "admin.folders.browse", {{"dir_id", music}});
        for (auto& d : m2.data["dirs"]) if (d["label"] == "cd1") CHECK(d["inside_root"] == true && d["addable"] == false);
        CHECK(m2.data["addable"] == false);
        fx.folders.roots.clear();
        // The walked base itself: refused over the network, only folders below it (owner decision 0.2).
        AdminReply base_add = fx.call("admin", "admin.folders.add", {{"dir_id", top.data["dir_id"]}});
        CHECK(base_add.result == "refused" && base_add.code == "outside_base" && fx.folders.added.empty());
        // A base that is not walked (a direct one such as ~/Music on the desktop host) can be added itself.
        fx.folders.walked.clear();
        AdminReply direct = fx.call("admin", "admin.folders.browse", json::object());
        CHECK(direct.data["addable"] == true);
        fx.folders.walked = {b};
    }
    std::string dump = m.data.dump() + v.data.dump() + top.data.dump();
    CHECK(dump.find("secret-song") == std::string::npos && dump.find(".mp3") == std::string::npos);   // no file names, ever
    CHECK(dump.find(fx.dir) == std::string::npos);                                                    // no paths either
    // Ids are stable: HMAC(core secret, kind || realpath); the alias resolves to the same folder id.
    CHECK(Fx::child(top, "alias") == vol);
    CHECK(fx.rpc->folder_id("dir", b + "/volume1") == vol);
    // A listed folder replaced by a symlink to outside: refused on the next request (realpath re-checked).
    std::string renamed = b + "/volume1-old";
    ::rename((b + "/volume1").c_str(), renamed.c_str());
    ln(fx.dir + "/fs/outside", b + "/volume1");
    AdminReply esc = fx.call("admin", "admin.folders.browse", {{"dir_id", vol}});
    CHECK(esc.result == "refused" && esc.code == "outside_base");
    AdminReply add = fx.call("admin", "admin.folders.add", {{"dir_id", vol}});
    CHECK(add.result == "refused" && add.code == "outside_base" && fx.folders.added.empty());
    // A dangling id: not_found.
    ::unlink((b + "/volume1").c_str());
    AdminReply gone = fx.call("admin", "admin.folders.browse", {{"dir_id", vol}});
    CHECK(gone.result == "refused" && gone.code == "not_found");
    // More than 500 sub-folders: truncated.
    for (int i = 0; i < 503; ++i) mkd(b + "/many/d" + std::to_string(i));
    top = fx.call("admin", "admin.folders.browse", json::object());
    AdminReply many = fx.call("admin", "admin.folders.browse", {{"dir_id", Fx::child(top, "many")}});
    CHECK(many.result == "ok" && many.data["truncated"] == true && many.data["dirs"].size() == 500);
    // Two bases: the top level lists the bases.
    mkd(fx.dir + "/fs/media");
    fx.folders.bases = {b, fx.dir + "/fs/media"};
    AdminReply two = fx.call("admin", "admin.folders.browse", json::object());
    CHECK(two.result == "ok" && two.data["dirs"].size() == 2 && two.data["parent_id"].is_null());
    CHECK(two.data["label"] == "" && two.data["crumbs"].size() == 1 && two.data["crumbs"][0]["dir_id"] == two.data["dir_id"]);
    AdminReply back = fx.call("admin", "admin.folders.browse", {{"dir_id", two.data["dir_id"]}});
    CHECK(back.result == "ok" && back.data["dirs"].size() == 2);
    {   // contract ask 1: with more than one base, a base's parent is the synthetic top; null only at the top
        AdminReply nb = fx.call("admin", "admin.folders.browse", {{"dir_id", Fx::child(two, "nas")}});
        CHECK(nb.result == "ok" && nb.data["parent_id"] == two.data["dir_id"]);
        CHECK(nb.data["crumbs"].size() == 2 && nb.data["crumbs"][0]["dir_id"] == two.data["dir_id"] && nb.data["crumbs"][1]["label"] == "nas");
        AdminReply nv = fx.call("admin", "admin.folders.browse", {{"dir_id", Fx::child(nb, "many")}});
        CHECK(nv.result == "ok" && nv.data["parent_id"] == nb.data["dir_id"] && nv.data["crumbs"].size() == 3);
    }
    // No base at all.
    fx.folders.bases = {};
    CHECK(fx.call("admin", "admin.folders.browse", json::object()).code == "not_found");
}

// A folder name settings.json cannot hold is listed but not addable, and the add says so ("unsupported", not "busy").
void unstorable_names() {
    Fx fx;
    std::string b = fx.nas();
    const std::string bad = "caf\xE9", line = "two\nlines";
    if (::mkdir((b + "/" + bad).c_str(), 0755) != 0) { std::printf("SKIP folder names that are not UTF-8 (this file system refuses them)\n"); return; }
    mkd(b + "/" + bad + "/inner");
    mkd(b + "/" + line);
    ln(b + "/" + bad, b + "/plain-link");
    AdminReply top = fx.call("admin", "admin.folders.browse", json::object());
    CHECK(top.result == "ok");
    int seen = 0;
    for (auto& d : top.data["dirs"]) {
        bool plain = d["label"] == "volume1";
        seen += !plain;
        CHECK(d["readable"] == true && d["addable"] == plain && d["root_id"].is_null());
    }
    CHECK(seen == 3);
    for (const std::string& label : {bad, line, std::string("plain-link")}) {
        AdminReply add = fx.call("admin", "admin.folders.add", {{"dir_id", Fx::child(top, label)}});
        CHECK(add.result == "refused" && add.code == "unsupported");
    }
    AdminReply in_bad = fx.call("admin", "admin.folders.browse", {{"dir_id", Fx::child(top, bad)}});   // it can still be opened
    CHECK(in_bad.result == "ok" && in_bad.data["addable"] == false && in_bad.data["dirs"].size() == 1 && in_bad.data["dirs"][0]["addable"] == false);
    CHECK(fx.call("admin", "admin.folders.add", {{"dir_id", Fx::child(in_bad, "inner")}}).code == "unsupported");
    // The local socket takes only UTF-8 text, but a plain link can lead there.
    json s = *fx.rpc->socket_command({{"cmd", "folders.add"}, {"path", b + "/plain-link"}});
    CHECK(s["ok"] == false && s["error"] == "unsupported");
    CHECK(fx.folders.added.empty());
}

// ---------------------------------------------------------------- roles and dispatch order
// core-wire review L3: a base whose realpath is "/" or the Core's config folder (or inside it) is no base;
// below a base that holds the config folder, the config folder is out of reach (not listed, not added).
void browse_bases() {
    Fx fx;
    const std::string cfg = fx.dir + "/cfg", fs = fx.dir + "/fs";
    mkd(cfg + "/run");
    mkd(cfg + "/backups");
    mkd(fs + "/music/a");
    mkd(fs + "/music/b");
    touch(fs + "/music/a/x.flac");
    fx.cfg_dir = cfg;
    fx.build();
    auto top = [&] { return fx.call("admin", "admin.folders.browse", json::object()); };
    fx.folders.bases = {"/"};
    AdminReply r = top();
    CHECK(r.result == "refused" && r.code == "not_found");
    ln("/", fs + "/rootlink");                     // e.g. ~/Music made a link to "/"
    fx.folders.bases = {fs + "/rootlink"};
    r = top();
    CHECK(r.result == "refused" && r.code == "not_found");
    fx.folders.bases = {cfg};
    CHECK(top().code == "not_found");
    fx.folders.bases = {cfg + "/run"};
    CHECK(top().code == "not_found");
    ln(cfg, fs + "/cfglink");
    fx.folders.bases = {fs + "/cfglink"};
    CHECK(top().code == "not_found");
    // "/" next to a real base: only the real one is left (no synthetic level).
    fx.folders.bases = {"/", fs + "/music"};
    r = top();
    CHECK(r.result == "ok" && r.data["label"] == "music" && r.data["parent_id"].is_null());
    // A base above the config folder: everything but the config folder.
    fx.folders.bases = {fx.dir};
    r = top();
    CHECK(r.result == "ok" && !Fx::child(r, "fs").empty() && Fx::child(r, "cfg").empty() && Fx::child(r, "backups") != "");
    if (!g_root) {
        // An unreadable ordinary child is still listed, but the config name must stay hidden.
        const std::string locked = fx.dir + "/locked";
        mkd(locked);
        CHECK(::chmod(cfg.c_str(), 0000) == 0 && ::chmod(locked.c_str(), 0000) == 0);
        AdminReply denied = top();
        CHECK(::chmod(cfg.c_str(), 0755) == 0 && ::chmod(locked.c_str(), 0755) == 0);
        bool saw_locked = false, saw_cfg = false;
        for (auto& d : denied.data["dirs"]) {
            if (d["label"] == "locked" && d["readable"] == false) saw_locked = true;
            if (d["label"] == "cfg") saw_cfg = true;
        }
        CHECK(denied.result == "ok" && saw_locked && !saw_cfg);
    }
    AdminReply f = fx.call("admin", "admin.folders.browse", {{"dir_id", Fx::child(r, "fs")}});
    CHECK(f.result == "ok" && Fx::child(f, "cfglink").empty() && !Fx::child(f, "music").empty());
    // A link listed while it pointed at a music folder, retargeted to the config folder: refused.
    ln(fs + "/music/a", fs + "/swap");
    AdminReply f2 = fx.call("admin", "admin.folders.browse", {{"dir_id", Fx::child(r, "fs")}});
    std::string sid = Fx::child(f2, "swap");
    CHECK(!sid.empty());
    ::unlink((fs + "/swap").c_str());
    ln(cfg, fs + "/swap");
    AdminReply sb = fx.call("admin", "admin.folders.browse", {{"dir_id", sid}});
    CHECK(sb.result == "refused" && sb.code == "outside_base");
    AdminReply sa = fx.call("admin", "admin.folders.add", {{"dir_id", sid}});
    CHECK(sa.result == "refused" && sa.code == "outside_base" && fx.folders.added.empty());
    // Root bases (review M1) are used as given, never resolved: one that is a link now reaches nothing.
    fx.folders.bases.clear();
    fx.folders.rbases = {fs + "/rootlink"};
    CHECK(top().result == "refused");
    fx.folders.rbases = {fs + "/swap"};            // a link to the config folder
    CHECK(top().result == "refused");
    ln(fs + "/music", fs + "/mlink");
    fx.folders.rbases = {fs + "/mlink"};           // a link to a plain folder: refused too (the base is the link)
    CHECK(top().result == "refused");
    fx.folders.rbases = {fs + "/music", "/"};       // a plain folder is a base; "/" never
    r = top();
    CHECK(r.result == "ok" && r.data["label"] == "music" && !Fx::child(r, "a").empty());
    fx.folders.rbases.clear();
}

void roles() {
    Fx fx;
    for (auto& w : AdminRpc::words()) {
        if (AdminRpc::min_role(w) != Role::Admin) continue;
        AdminReply r = fx.call("listener", w, json::object());
        check(r.result == "refused" && r.code == "forbidden", "listener -> forbidden: " + w);
        Caller none;
        none.device_id = "x";
        check(fx.rpc->handle(none, w, json::object()).code == "forbidden", "no role -> forbidden: " + w);
    }
    CHECK(AdminRpc::min_role("device.forget") == Role::Listener);
    CHECK(fx.call("admin", "events.subscribe", json::object()).code == "unknown_command");   // C-04, not this table
    CHECK(!AdminRpc::knows("pair.request") && !AdminRpc::knows("library.browse"));
    // An admin may demote itself; the change is in auth.db and the dispatcher reads it per request.
    AdminReply r = fx.call("admin", "admin.devices.set_role", {{"device_id", ADMIN}, {"role", "listener"}});
    CHECK(r.result == "ok" && fx.auth.device(ADMIN)->role == Role::Listener);
    // An admin revoking itself: like device.forget, the reply goes out first, then the dispatcher closes the sockets.
    Fx fy;
    AdminReply sr = fy.call("admin", "admin.devices.revoke", {{"device_id", ADMIN}});
    CHECK(sr.result == "ok" && sr.close_caller_after && fy.server.closed.empty() && fy.auth.device(ADMIN)->revoked_at != 0);
    CHECK(sr.data["sockets_closed"] == 2);
    // Owner transfer to itself is a no-op.
    AdminReply same_owner = fy.call("owner", "admin.devices.set_role", {{"device_id", OWNER}, {"role", "owner"}});
    CHECK(same_owner.result == "ok" && same_owner.data["previous_owner"].is_null() && fy.auth.device(OWNER)->role == Role::Owner);
    // pairing.open: role admin is passed through; ttl bounds come from the schema.
    AdminReply po = fy.call("admin", "admin.pairing.open", {{"ttl_sec", 300}, {"role", "admin"}});
    CHECK(po.result == "ok" && fy.server.last_ttl == 300 && fy.server.last_role == Role::Admin && po.data["expires_in_sec"] == 300);
    // settings.set: restart_required reports the build's restart keys.
    Fx fz({"rescan_interval_min"});
    AdminReply ss = fz.call("admin", "admin.settings.set", {{"values", {{"rescan_interval_min", 60}, {"max_streams", 3}}}});
    CHECK(ss.result == "ok" && ss.data["restart_required"] == json::array({"rescan_interval_min"}));
    CHECK(fz.settings->effective().max_streams == 3);
    AdminReply sg = fz.call("admin", "admin.settings.get", {{"keys", {"rescan_interval_min"}}});
    CHECK(sg.data["values"]["rescan_interval_min"]["restart_required"] == true && sg.data["values"]["rescan_interval_min"]["value"] == 60);
    // self_lockout only for lan_only from a Tailscale session; lan_and_tailscale is fine.
    Caller ts = fz.as("admin");
    ts.over_tailscale = true;
    CHECK(fz.rpc->handle(ts, "admin.settings.set", {{"values", {{"bind_mode", "lan_and_tailscale"}}}}).result == "ok");
    CHECK(fz.rpc->handle(ts, "admin.settings.set", {{"values", {{"bind_mode", "lan_only"}}}}).code == "self_lockout");
    // candidates: the refresh limit is per 30 s; a plain read is always allowed.
    CHECK(fz.call("admin", "admin.folders.candidates", {{"refresh", true}}).result == "ok");
    CHECK(fz.call("admin", "admin.folders.candidates", json::object()).result == "ok");
    CHECK(fz.call("admin", "admin.folders.candidates", {{"refresh", true}}).code == "rate_limited");
    // health warnings use §5.4 names only.
    fz.folders.roots = {root("0ggjpnsdearrp7xe8yxbxnq4p6", "/x", "offline"), root("x526b920rcfx3f1175emk63mwa", "/y", "unreadable")};
    AdminReply h = fz.call("owner", "admin.health", json::object());
    std::set<std::string> allowed = {"disk_low", "root_offline", "root_unreadable", "tailscale_unbound", "no_listener", "clock_skew",
                                     "library_db_too_new", "backup_stale", "library_put_aside", "library_damaged", "library_was_missing"};
    for (auto& x : h.data["warnings"]) CHECK(allowed.count(x.get<std::string>()) == 1);
    CHECK(h.data["roots_offline"] == 1 && h.data["roots_unreadable"] == 1);
    CHECK(in_list(h.data["warnings"], "root_offline") && in_list(h.data["warnings"], "tailscale_unbound"));
    {   // The library's own backup counts, not that of the devices; and what the daemon knows about library.db is told.
        auto warned = [&](const char* w) { return in_list(fz.call("owner", "admin.health", json::object()).data["warnings"], w); };
        auto aged = [&](const std::string& n, int hours) { touch(fz.dir + "/backups/" + n); timespec t[2] = {{::time(nullptr) - hours * 3600, 0}, {::time(nullptr) - hours * 3600, 0}}; ::utimensat(AT_FDCWD, (fz.dir + "/backups/" + n).c_str(), t, 0); };
        aged("auth-0000000000001.db", 1); aged("settings-0000000000001.json", 1); aged("library-0000000000001.db", 47);
        CHECK(!warned("backup_stale") && !warned("library_damaged") && !warned("library_was_missing"));
        aged("library-0000000000001.db", 49);
        CHECK(warned("backup_stale"));
        CHECK(fz.call("owner", "admin.status", json::object()).data["last_backup_ms"].get<int64_t>() < now_unix_ms() - 48LL * 3600 * 1000);
        fz.damaged = true; fz.kept = {"library-0000000000001.db"};
        fz.build();
        CHECK(warned("library_damaged") && warned("library_was_missing"));
        ::unlink((fz.dir + "/backups/library-0000000000001.db").c_str());
        CHECK(!warned("library_was_missing"));
    }
    AdminReply st = fz.call("owner", "admin.status", json::object());
    CHECK(st.data["schema"]["auth"] == 2 && st.data["addresses"].size() == 1 && st.data["addresses"][0]["class"] == "lan");
    CHECK(st.data["uptime_sec"].get<int64_t>() >= 5400);
}

void local_run_status() {
    RunStatus first;
    Fx fx;
    const std::string path = fx.cfg_dir + "/core.run";
    auto status = [&](const char* role) { return fx.call(role, "admin.status", json::object()); };
    CHECK(!status("owner").data.contains("reporting"));
    fx.reporting = [&first] { return first.snapshot(true, false, true); };
    fx.build();
    CHECK(!status("owner").data.contains("reporting"));   // before ready
    first.begin(fx.cfg_dir);
    CHECK(platform::private_to_user(path));
    auto marker = platform::read_file_bounded(path, 1);
    CHECK(marker && *marker == Bytes{'R'});
    json report = status("owner").data["reporting"];
    const std::string token = report.is_object() ? report.value("run", "") : "";
    CHECK(token.size() == 32 && token.find_first_not_of("0123456789abcdef") == std::string::npos);
    const json expected = {{"run", token}, {"previous", "unknown"}, {"scan_error", true},
                           {"worker_restart", false}, {"disk_low", true}};
    CHECK(report == expected);
    CHECK(status("admin").data["reporting"] == expected);
    CHECK(status("listener").code == "forbidden");
    CHECK(!fx.call("admin", "admin.health", json::object()).data.contains("reporting"));
    CHECK(!fx.rpc->health_event().contains("reporting"));
    first.finish(false);
    first.finish(true);  // a repeated cleanup cannot rewrite the outcome
    CHECK(!status("owner").data.contains("reporting"));
    {
        RunStatus next;
        next.begin(fx.cfg_dir);
        json v = next.snapshot(false, true, false);
        CHECK(v["run"] != token && v["previous"] == "clean");
        CHECK(v["worker_restart"] == true && v["scan_error"] == false && v["disk_low"] == false);
        // Simulate a process that never got to finish().
    }
    RunStatus recovered;
    recovered.begin(fx.cfg_dir);
    CHECK(recovered.snapshot(false, false, false)["previous"] == "unclean");
    recovered.finish(true);
    RunStatus after_forced;
    after_forced.begin(fx.cfg_dir);
    CHECK(after_forced.snapshot(false, false, false)["previous"] == "forced");
    after_forced.finish(false);

    // A file with unrelated content or a symlink must never be read as a run.
    const uint8_t other = 'X';
    CHECK(platform::write_file_atomic(path, &other, 1, 0600));
    RunStatus invalid;
    invalid.begin(fx.cfg_dir);
    CHECK(invalid.snapshot(false, false, false).is_null());
    marker = platform::read_file_bounded(path, 1);
    CHECK(marker && *marker == Bytes{'X'});
    CHECK(::unlink(path.c_str()) == 0);
    ln(fx.dir + "/auth.db", path);
    RunStatus linked;
    linked.begin(fx.cfg_dir);
    CHECK(linked.snapshot(false, false, false).is_null());
    CHECK(std::filesystem::is_symlink(path));
}

// ---------------------------------------------------------------- local socket (ADMIN.md §8)
void socket_words() {
    Fx fx;
    std::string b = fx.nas();
    auto sock = [&](json req) { auto r = fx.rpc->socket_command(req); return r ? *r : json{{"none", true}}; };
    CHECK(sock({{"cmd", "claim.open"}}).contains("none"));   // C-05: not served here
    CHECK(sock({{"cmd", "status"}}).contains("none"));       // v1 words stay in admin.cpp
    json l = sock({{"cmd", "folders.list"}});
    CHECK(l["ok"] == true && l["folders"].empty() && l["max_folders"] == 32);
    // The shell may add any readable folder, also outside the detection bases.
    mkd(fx.dir + "/elsewhere/music");
    json a = sock({{"cmd", "folders.add"}, {"path", fx.dir + "/elsewhere/music/"}});
    CHECK(a["ok"] == true && a["path"] == fx.dir + "/elsewhere/music");
    CHECK(fx.folders.confined == std::vector<bool>{false});   // the shell is not confined to the bases
    CHECK(sock({{"cmd", "folders.add"}, {"path", fx.dir + "/elsewhere/music"}})["error"] == "exists");
    CHECK(sock({{"cmd", "folders.add"}, {"path", fx.dir + "/elsewhere"}})["error"] == "overlaps");
    CHECK(sock({{"cmd", "folders.add"}, {"path", fx.dir + "/nope"}})["error"] == "not_found");
    CHECK(sock({{"cmd", "folders.add"}, {"path", "relative/path"}})["error"] == "bad_request");
    CHECK(sock({{"cmd", "folders.add"}})["error"] == "bad_request");
    l = sock({{"cmd", "folders.list"}});
    CHECK(l["folders"].size() == 1 && l["folders"][0]["path"] == fx.dir + "/elsewhere/music");   // full path for the shell
    CHECK(sock({{"cmd", "folders.remove"}, {"root_id", "x526b920rcfx3f1175emk63mwa"}})["ok"] == true);
    CHECK(sock({{"cmd", "folders.remove"}, {"root_id", "x526b920rcfx3f1175emk63mwa"}})["error"] == "not_found");
    CHECK(sock({{"cmd", "folders.remove"}, {"root_id", "../x"}})["error"] == "bad_request");
    fx.folders.locked = true;
    CHECK(sock({{"cmd", "folders.add"}, {"path", fx.dir + "/elsewhere/music"}})["error"] == "locked");
    fx.folders.locked = false;
    // settings
    json g = sock({{"cmd", "settings.get"}});
    CHECK(g["ok"] == true && g["values"].size() == 8 && g["values"]["max_streams"]["value"] == 4);
    CHECK(sock({{"cmd", "settings.get"}, {"keys", {"password"}}})["error"] == "bad_request");
    json s = sock({{"cmd", "settings.set"}, {"values", {{"max_transcodes", 3}, {"discovery", false}}}});
    CHECK(s["ok"] == true && s["applied"] == json::array({"discovery", "max_transcodes"}));
    CHECK(fx.settings->effective().max_transcodes == 3 && !fx.settings->effective().mdns_enabled);
    CHECK(sock({{"cmd", "settings.set"}, {"values", {{"max_transcodes", 9}}}})["error"] == "bad_request");
    CHECK(sock({{"cmd", "settings.set"}, {"values", {{"bind_mode", "lan_only"}}}})["ok"] == true);   // no self_lockout on the socket
    // devices: the shell hands ownership over; the owner is never demoted or revoked.
    json t = sock({{"cmd", "devices.set_role"}, {"device_id", V1ADMIN}, {"role", "owner"}});
    CHECK(t["ok"] == true && t["previous_owner"] == OWNER);
    CHECK(fx.auth.device(OWNER)->role == Role::Admin && fx.auth.device(V1ADMIN)->role == Role::Owner);
    CHECK(sock({{"cmd", "devices.set_role"}, {"device_id", V1ADMIN}, {"role", "listener"}})["error"] == "forbidden");
    CHECK(sock({{"cmd", "devices.set_role"}, {"device_id", LISTENER}, {"role", "admin"}})["role"] == "admin");
    CHECK(sock({{"cmd", "devices.set_role"}, {"device_id", "nobody"}, {"role", "admin"}})["error"] == "not_found");
    CHECK(sock({{"cmd", "devices.set_role"}, {"device_id", LISTENER}, {"role", "root"}})["error"] == "bad_request");
}

// ---------------------------------------------------------------- review M1 / L2: races on the owner row
// Each round: one thread changes ownership while another revokes / forgets the target, started together
// with a varying skew. Before the statement-level guard, some rounds ended with no owner at all.
template <class F1, class F2>
void race(F1 f1, F2 f2, int skew_us) {
    std::atomic<int> go{0};
    std::thread t1([&] { while (go.load() == 0) {} f1(); });
    std::thread t2([&] { while (go.load() == 0) {} if (skew_us > 0) std::this_thread::sleep_for(std::chrono::microseconds(skew_us)); f2(); });
    go = 1;
    t1.join();
    t2.join();
}

void owner_races(int iters) {
    Fx fx;
    auto reset = [&] {
        Db raw;
        raw.open(fx.dir + "/auth.db", false);
        raw.exec("UPDATE paired_devices SET role='admin', revoked_at=0, token_hash='h'");
        raw.exec("UPDATE paired_devices SET role='owner' WHERE device_id='cj5qbse1cv9eex70zn5s35jhf7'");
    };
    auto owners = [&] {
        int n = 0;
        for (auto& d : fx.auth.devices()) if (!d.revoked_at && d.role == Role::Owner) ++n;
        return n;
    };
    Caller owner = fx.as("owner"), admin = fx.as("admin"), target;
    target.device_id = V1ADMIN; target.role = Role::Admin; target.sid = 2; target.session_gen = 1;
    // The M1 race interleaved by hand (deterministic): the caller's check sees the target as an admin,
    // then the owner hands ownership to it, then the caller's write lands. It must be refused.
    {
        reset();
        auto seen = fx.auth.device(V1ADMIN);
        CHECK(seen && seen->role == Role::Admin);   // the check passes ...
        CHECK(fx.rpc->handle(owner, "admin.devices.set_role", {{"device_id", V1ADMIN}, {"role", "owner"}}).result == "ok");
        CHECK(fx.auth.revoke(V1ADMIN) == DbResult::Forbidden);   // ... the stale revoke is refused by the statement
        CHECK(owners() == 1 && fx.auth.device(V1ADMIN)->role == Role::Owner);
        reset();
        // device.forget with the role read at dispatch time (admin), after the device became the owner.
        CHECK(fx.rpc->handle(owner, "admin.devices.set_role", {{"device_id", V1ADMIN}, {"role", "owner"}}).result == "ok");
        AdminReply f = fx.rpc->handle(target, "device.forget", json::object());
        CHECK(f.code == "forbidden" && !f.close_caller_after && owners() == 1);
        reset();
        // A transfer from an owner that was demoted meanwhile.
        CHECK(fx.rpc->handle(owner, "admin.devices.set_role", {{"device_id", V1ADMIN}, {"role", "owner"}}).result == "ok");
        CHECK(fx.rpc->handle(owner, "admin.devices.set_role", {{"device_id", LISTENER}, {"role", "owner"}}).code == "forbidden");
        CHECK(owners() == 1 && fx.auth.device(V1ADMIN)->role == Role::Owner);
    }
    int revoke_bad = 0, forget_bad = 0, double_bad = 0, double_both_ok = 0;
    for (int i = 0; i < iters; ++i) {
        reset();
        AdminReply r1, r2;
        race([&] { r1 = fx.rpc->handle(admin, "admin.devices.revoke", {{"device_id", V1ADMIN}}); },
             [&] { r2 = fx.rpc->handle(owner, "admin.devices.set_role", {{"device_id", V1ADMIN}, {"role", "owner"}}); }, i % 200);
        if (owners() != 1) ++revoke_bad;
    }
    for (int i = 0; i < iters; ++i) {
        reset();
        AdminReply r1, r2;
        race([&] { r1 = fx.rpc->handle(target, "device.forget", json::object()); },
             [&] { r2 = fx.rpc->handle(owner, "admin.devices.set_role", {{"device_id", V1ADMIN}, {"role", "owner"}}); }, i % 200);
        if (owners() != 1) ++forget_bad;
    }
    for (int i = 0; i < iters; ++i) {
        reset();
        AdminReply r1, r2;
        race([&] { r1 = fx.rpc->handle(owner, "admin.devices.set_role", {{"device_id", V1ADMIN}, {"role", "owner"}}); },
             [&] { r2 = fx.rpc->handle(owner, "admin.devices.set_role", {{"device_id", LISTENER}, {"role", "owner"}}); }, i % 200);
        if (owners() != 1) ++double_bad;
        if (r1.result == "ok" && r2.result == "ok") ++double_both_ok;
    }
    check(revoke_bad == 0, "revoke vs transfer: rounds without exactly one owner = " + std::to_string(revoke_bad));
    check(forget_bad == 0, "device.forget vs transfer: rounds without exactly one owner = " + std::to_string(forget_bad));
    check(double_bad == 0, "two transfers at once: rounds without exactly one owner = " + std::to_string(double_bad));
    check(double_both_ok == 0, "two transfers at once by one owner: both succeeded in " + std::to_string(double_both_ok) + " rounds");
    std::printf("owner races: %d rounds each\n", iters);
}

// ---------------------------------------------------------------- review M2: browse while a folder is swapped
// A thread swaps base/vol between the real folder and a symlink to a folder outside the base; no reply
// may ever list the outside folder's child. (The reviewer's probe P3; 619 of 10,000 replies leaked before.)
void browse_swap(int iters) {
    Fx fx;
    std::string base = fx.dir + "/fs/nas", out = fx.dir + "/fs/outside";
    mkd(base + "/vol/inside_child");
    mkd(out + "/SECRET_OUTSIDE_DIR");
    fx.folders.bases = {base};
    AdminReply top = fx.call("admin", "admin.folders.browse", json::object());
    std::string vol = Fx::child(top, "vol");
    CHECK(!vol.empty());
    std::atomic<bool> stop{false};
    std::string v = base + "/vol", real = base + "/vol.real";
    std::thread sw([&] {
        while (!stop) {
            ::rename(v.c_str(), real.c_str());
            if (::symlink(out.c_str(), v.c_str()) != 0) {}
            ::unlink(v.c_str());
            ::rename(real.c_str(), v.c_str());
        }
    });
    int leak = 0, okc = 0, add_out = 0;
    for (int i = 0; i < iters; ++i) {
        AdminReply r = fx.call("admin", "admin.folders.browse", {{"dir_id", vol}});
        if (r.result == "ok") { ++okc; if (r.data.dump().find("SECRET_OUTSIDE_DIR") != std::string::npos) ++leak; }
        if (i % 10 == 0) {
            fx.folders.added.clear();
            AdminReply a = fx.call("admin", "admin.folders.add", {{"dir_id", vol}});
            if (a.result == "ok") {
                for (auto& p : fx.folders.added) if (p.find("/outside") != std::string::npos) ++add_out;
                fx.folders.roots.clear();
            }
        }
    }
    stop = true;
    sw.join();
    check(leak == 0, "browse during swaps: replies listing an outside child = " + std::to_string(leak) + " of " + std::to_string(okc) + " ok");
    check(add_out == 0, "add during swaps: roots recorded outside the base = " + std::to_string(add_out));
    std::printf("browse swap: %d requests, %d ok\n", iters, okc);
}

// ---------------------------------------------------------------- review L1: write failures answer busy
void write_failures() {
    Fx fx;
    std::string fail_op;
    AuthDb::write_fault_hook() = [&](const char* op) { return fail_op == op; };
    fail_op = "revoke";
    AdminReply r = fx.call("admin", "admin.devices.revoke", {{"device_id", V1ADMIN}});
    CHECK(r.code == "busy" && fx.auth.device(V1ADMIN)->revoked_at == 0);
    CHECK(fx.server.closed == std::vector<std::string>{V1ADMIN});   // the device's sockets are closed anyway
    AdminReply f = fx.call("listener", "device.forget", json::object());
    CHECK(f.code == "busy" && f.close_caller_after);
    fail_op = "rename";
    CHECK(fx.call("admin", "admin.devices.rename", {{"device_id", V1ADMIN}, {"name", "x"}}).code == "busy");
    fail_op = "set_role";
    CHECK(fx.call("admin", "admin.devices.set_role", {{"device_id", V1ADMIN}, {"role", "listener"}}).code == "busy");
    fail_op = "make_owner";
    CHECK(fx.call("owner", "admin.devices.set_role", {{"device_id", V1ADMIN}, {"role", "owner"}}).code == "busy");
    CHECK(fx.auth.device(OWNER)->role == Role::Owner);
    json sr = *fx.rpc->socket_command({{"cmd", "devices.set_role"}, {"device_id", V1ADMIN}, {"role", "owner"}});
    CHECK(sr["error"] == "busy");
    fail_op.clear();
    AuthDb::write_fault_hook() = nullptr;
    CHECK(fx.call("admin", "admin.devices.revoke", {{"device_id", V1ADMIN}}).result == "ok");
    // settings: a failed write is busy and nothing changes (settings.json in a removed folder)
    rm_rf(fx.dir + "/settings.json");
    ::mkdir((fx.dir + "/settings.json").c_str(), 0700);   // a directory: the atomic rename fails
    AdminReply s = fx.call("admin", "admin.settings.set", {{"values", {{"max_streams", 3}}}});
    CHECK(s.code == "busy" && fx.settings->effective().max_streams == 4 && fx.applied.empty());
}

// ---------------------------------------------------------------- settings store: new keys
void settings_store() {
    std::string dir = make_dir();
    std::vector<std::string> w;
    ::setenv("FIDENNE_ART_CACHE_MB", "256", 1);
    Config c = Config::from_env(&w);
    ::unsetenv("FIDENNE_ART_CACHE_MB");
    {
        SettingsStore s(dir + "/settings.json", c);
        s.load();
        EffectiveSettings e = s.effective();
        CHECK(e.max_streams == 4 && e.max_transcodes == 2 && e.rescan_interval_min == 360 && e.name == "FIDENNE Core");
        CHECK(e.art_cache_mb == 256 && e.is_locked(SettingKey::ArtCacheMb));
        // all or nothing
        CHECK(s.set_many({{SettingKey::MaxStreams, 8}, {SettingKey::ArtCacheMb, 100}}, std::nullopt) == SetResult::Locked);
        CHECK(s.effective().max_streams == 4);
        CHECK(s.set_many({{SettingKey::MaxStreams, 8}, {SettingKey::RescanIntervalMin, 3}}, std::nullopt) == SetResult::Invalid);
        CHECK(s.effective().max_streams == 4);
        CHECK(s.set_many({{SettingKey::MaxStreams, 8}, {SettingKey::RescanIntervalMin, 0}}, std::string("Shelf")) == SetResult::Ok);
        CHECK(s.set_int(SettingKey::MaxTranscodes, 8) == SetResult::Ok && s.set_int(SettingKey::MaxTranscodes, 9) == SetResult::Invalid);
        CHECK(s.set_int(SettingKey::Port, 20000) == SetResult::Invalid);   // the port is not an admin setting
        CHECK(s.set_name(std::string(64, 'x')) == SetResult::Invalid);
    }
    {
        SettingsStore s(dir + "/settings.json", c);
        s.load();
        EffectiveSettings e = s.effective();
        CHECK(e.max_streams == 8 && e.rescan_interval_min == 0 && e.max_transcodes == 8 && e.name == "Shelf");
        Config out;
        s.apply(out);
        CHECK(out.max_streams == 8 && out.max_transcodes == 8 && out.rescan_interval_min == 0 && out.art_cache_mb == 256);
    }
    {   // FIDENNE_PARENT_PID: pure decimal digits in 1..4294967295, otherwise warning and 0
        auto parse_pid = [](const std::string& v, std::vector<std::string>& warnings) {
            ::setenv("FIDENNE_PARENT_PID", v.c_str(), 1);
            Config parsed = Config::from_env(&warnings);
            ::unsetenv("FIDENNE_PARENT_PID");
            return parsed.parent_pid;
        };
        std::vector<std::string> pw;
        CHECK(parse_pid("1", pw) == 1 && pw.empty());
        CHECK(parse_pid("4294967295", pw) == 4294967295LL && pw.empty());
        for (const char* bad : {"0", "4294967296", "-1", "+5", "12a", " 5", "0x10"}) {
            pw.clear();
            CHECK(parse_pid(bad, pw) == 0);
            CHECK(pw == std::vector<std::string>{"invalid_FIDENNE_PARENT_PID"});
        }
    }
    {   // app host defaults (words.json default_app)
        std::vector<std::string> w2;
        ::setenv("FIDENNE_HOST_TYPE", "app", 1);
        Config a = Config::from_env(&w2);
        ::unsetenv("FIDENNE_HOST_TYPE");
        SettingsStore s(dir + "/other.json", a);
        s.load();
        CHECK(s.effective().max_streams == 2 && s.effective().max_transcodes == 1 && !s.effective().status_page_enabled);
    }
    {   // a stored value out of range is ignored with a warning
        touch(dir + "/bad.json", R"({"max_streams": 99, "name": ""})");
        SettingsStore s(dir + "/bad.json", c);
        SettingsLoadReport rep = s.load();
        CHECK(s.effective().max_streams == 4 && s.effective().name == "FIDENNE Core");
        CHECK(rep.warnings.size() == 2);
    }
    rm_rf(dir);
}

// ---------------------------------------------------------------- backups
void backups() {
    std::string dir = make_dir();
    AuthDb a;
    a.open(dir + "/auth.db", dir + "/backups");
    mkd(dir + "/backups");
    touch(dir + "/settings.json", "{\"version\":1}\n");
    touch(dir + "/backups/auth-v1-premigration-0000000000001.db");
    for (int i = 0; i < 9; ++i) { AdminRpc::snapshot_config(a, dir + "/settings.json", dir + "/backups"); ::usleep(2000); }
    CHECK(count_files(dir + "/backups", "auth-") - count_files(dir + "/backups", "auth-v") == 7);
    CHECK(count_files(dir + "/backups", "settings-") == 7);
    CHECK(count_files(dir + "/backups", "auth-v1-premigration-") == 1);   // never rotated away
    // Backups of an auth.db without devices never push out those with devices.
    {
        Db raw;
        raw.open(dir + "/auth.db", false);
        CHECK(raw.exec("INSERT INTO paired_devices(device_id, device_pub, device_pub_fp, token_hash, created_at) VALUES('d1', x'00', 'f', 't', 1)"));
        for (int i = 0; i < 3; ++i) { AdminRpc::snapshot_config(a, dir + "/settings.json", dir + "/backups"); ::usleep(2000); }
        CHECK(raw.exec("DELETE FROM paired_devices"));
        for (int i = 0; i < 9; ++i) { AdminRpc::snapshot_config(a, dir + "/settings.json", dir + "/backups"); ::usleep(2000); }
        CHECK(count_files(dir + "/backups", "auth-") - count_files(dir + "/backups", "auth-v") == 10);
    }
    // An empty auth.db next to backups, or with a -wal that has something in it: no new identity is made over it.
    for (bool wal : {false, true}) {
        std::string p = dir + (wal ? "/w/auth.db" : "/auth2.db");
        mkd(dir + "/w");
        touch(p, "");
        if (wal) touch(p + "-wal", "something");
        AuthDb e;
        CHECK(!e.open(p, dir + (wal ? "/w/none" : "/backups")));
        struct stat s{};
        CHECK(::stat(p.c_str(), &s) == 0 && s.st_size == 0 && (::access((p + "-wal").c_str(), F_OK) == 0) == wal);
    }
    { AuthDb e; touch(dir + "/w/new.db", ""); CHECK(e.open(dir + "/w/new.db", dir + "/w/none")); }   // a first start that stopped early goes on
    rm_rf(dir);
}

} // namespace

static void events_told() {
    using V = std::vector<std::string>;
    Fx fx;
    V& told = fx.server.told;
    auto is = [&](const V& want) { bool same = told == want; told.clear(); return same; };
    auto dev = [](const char* change, const char* id) { return std::string("devices ") + change + " " + id; };
    CHECK(fx.call("admin", "admin.devices.rename", {{"device_id", V1ADMIN}, {"name", "Secret name"}}).result == "ok");
    CHECK(is({dev("renamed", V1ADMIN)}));
    CHECK(fx.call("admin", "admin.devices.set_role", {{"device_id", V1ADMIN}, {"role", "listener"}}).result == "ok");
    CHECK(is({std::string("restrict ") + V1ADMIN, dev("role_changed", V1ADMIN)}));
    CHECK(fx.call("admin", "admin.devices.set_role", {{"device_id", OWNER}, {"role", "listener"}}).result == "refused");
    CHECK(fx.call("admin", "admin.devices.revoke", {{"device_id", OWNER}}).result == "refused");
    CHECK(fx.call("owner", "device.forget", json::object()).result == "refused");
    CHECK(is({}));
    CHECK(fx.call("admin", "admin.devices.revoke", {{"device_id", V1ADMIN}}).result == "ok");
    CHECK(is({dev("revoked", V1ADMIN)}));
    CHECK(fx.call("owner", "admin.devices.set_role", {{"device_id", LISTENER}, {"role", "owner"}}).result == "ok");
    CHECK(is({dev("role_changed", LISTENER), dev("role_changed", OWNER)}));
    CHECK(fx.call("admin", "admin.devices.revoke", {{"device_id", ADMIN}}).result == "ok");   // itself
    CHECK(is({dev("revoked", ADMIN)}));
    Fx fy;
    CHECK(fy.call("listener", "device.forget", json::object()).result == "ok");
    CHECK(fy.server.told == V{dev("revoked", LISTENER)});
    json h = fy.rpc->health_event(), full = fy.call("admin", "admin.health", json::object()).data;
    CHECK(h.size() == 5 && h["warnings"] == full["warnings"] && h["scanning"] == full["scanning"]);
    CHECK(h["roots_online"] == full["roots_online"] && h["active_streams"] == full["active_streams"]);
    CHECK(h["roots_offline"] == full["roots_offline"].get<int>() + full["roots_unreadable"].get<int>());
}

// ---------------------------------------------------------------- A-02 app-host additions + pipe status/playing
static void config_max_stream_devices() {
    auto has = [](const std::vector<std::string>& w, const std::string& s) { return std::find(w.begin(), w.end(), s) != w.end(); };
    auto check_env = [&](const char* val, int want, bool warn) {
        if (val) ::setenv("FIDENNE_MAX_STREAM_DEVICES", val, 1);
        else ::unsetenv("FIDENNE_MAX_STREAM_DEVICES");
        std::vector<std::string> w;
        Config c = Config::from_env(&w);
        CHECK(c.max_stream_devices == want);
        CHECK(has(w, "invalid_FIDENNE_MAX_STREAM_DEVICES") == warn);
        ::unsetenv("FIDENNE_MAX_STREAM_DEVICES");
    };
    check_env(nullptr, 0, false);
    check_env("0", 0, false);
    check_env("2", 2, false);
    check_env("16", 16, false);
    check_env("-1", 0, true);
    check_env("17", 0, true);
    check_env("99", 0, true);
    check_env("abc", 0, true);
}

static void max_stream_devices_limit() {
    std::vector<std::pair<std::string, bool>> active;
    CHECK(Server::can_start_device_stream(active, "A", 0));
    CHECK(Server::can_start_device_stream(active, "A", 2));
    active.push_back({"A", false});
    active.push_back({"A", false});
    CHECK(!Server::can_start_device_stream(active, "A", 2));
    CHECK(Server::can_start_device_stream(active, "B", 2));
    active.push_back({"B", false});
    CHECK(!Server::can_start_device_stream(active, "C", 2));
    CHECK(Server::can_start_device_stream(active, "B", 2));
    CHECK(Server::can_start_device_stream(active, "C", 0));
    active.push_back({"D", true});
    std::vector<std::pair<std::string, bool>> one{{"A", false}, {"D", true}};
    CHECK(Server::can_start_device_stream(one, "C", 2));
    CHECK(!Server::can_start_device_stream(one, "B", 1));
}

static void network_devices_list_has_no_playing() {
    Fx fx;
    AdminReply r = fx.call("admin", "admin.devices.list", json::object());
    CHECK(r.result == "ok" && r.data["devices"].is_array() && r.data["devices"].size() == 4);
    for (auto& d : r.data["devices"]) CHECK(d.is_object() && !d.contains("playing"));
}

static void socket_devices_rename_and_wrong_types() {
    Fx fx;
    auto sock = [&](const json& req) {
        auto r = fx.rpc->socket_command(req);
        return r ? *r : json{{"none", true}};
    };
    const json valid{{"cmd", "devices.rename"}, {"device_id", V1ADMIN}, {"name", "Living room"}};
    CHECK(well_typed(valid));
    json ok = sock(valid);
    CHECK(ok["ok"] == true);
    CHECK(fx.auth.device(V1ADMIN)->name && *fx.auth.device(V1ADMIN)->name == "Living room");
    CHECK(fx.server.told == std::vector<std::string>{"devices renamed " + std::string(V1ADMIN)});
    fx.server.told.clear();

    AuthDb::write_fault_hook() = [](const char* op) { return std::strcmp(op, "rename") == 0; };
    json busy = sock({{"cmd", "devices.rename"}, {"device_id", V1ADMIN}, {"name", "Other"}});
    AuthDb::write_fault_hook() = nullptr;
    CHECK(busy["ok"] == false && busy["error"] == "busy");
    CHECK(fx.auth.device(V1ADMIN)->name && *fx.auth.device(V1ADMIN)->name == "Living room");

    const json wrong[] = {json(5), json(nullptr), json(true), json::array(), json::object()};
    for (const char* key : {"device_id", "name"}) {
        for (const auto& bad : wrong) {
            json req = valid;
            req[key] = bad;
            CHECK(!well_typed(req));
            json r = sock(req);
            CHECK(r.is_object() && r["ok"] == false && r["error"] == "bad_request");
        }
    }
    const json bad_reqs[] = {
        json{{"cmd", "devices.rename"}, {"name", "No id"}},
        json{{"cmd", "devices.rename"}, {"device_id", V1ADMIN}},
        json{{"cmd", "devices.rename"}, {"device_id", ""}, {"name", "x"}},
        json{{"cmd", "devices.rename"}, {"device_id", std::string(41, 'a')}, {"name", "x"}},
        json{{"cmd", "devices.rename"}, {"device_id", V1ADMIN}, {"name", ""}},
        json{{"cmd", "devices.rename"}, {"device_id", V1ADMIN}, {"name", "bad\x01name"}},
    };
    for (const auto& req : bad_reqs) {
        json r = sock(req);
        CHECK(r.is_object() && r["ok"] == false && r["error"] == "bad_request");
    }
    CHECK(fx.auth.device(V1ADMIN)->name && *fx.auth.device(V1ADMIN)->name == "Living room");
    json nf = sock({{"cmd", "devices.rename"}, {"device_id", "0dgtfzpvec85wvmz5jrd5b4xvr"}, {"name", "x"}});
    CHECK(nf["ok"] == false && nf["error"] == "not_found");
}

static void playing_track_lifecycle() {
    std::map<std::string, PlayingTrack> p;
    p["A"] = make_playing_track("Song", "Artist", "/m/a.flac", 1000, 7, 2000);
    CHECK(p["A"].expires_ms == 2000 + 1000 + 5000);
    playing_stream_ended(p, "A", 7);
    CHECK(p.count("A") == 1);
    p["B"] = make_playing_track("Short", "", "/m/b.flac", 0, 8, 2000);
    CHECK(p["B"].expires_ms == 0);
    playing_stream_ended(p, "B", 8);
    CHECK(p.count("B") == 0);
    auto j = playing_json(p, 7999);
    CHECK(j.size() == 1 && j["A"]["title"] == "Song" && j["A"]["artist"] == "Artist" && j["A"]["path"] == "/m/a.flac");
    j = playing_json(p, 8000);
    CHECK(j.empty() && p.empty());
}

static void status_addresses_helper() {
    json b = json::array();
    b.push_back({{"ip", "192.0.2.10"}, {"port", 19420}, {"class", "lan"}});
    b.push_back({{"ip", "100.64.1.2"}, {"port", 19420}, {"class", "tailscale"}});
    b.push_back({{"ip", "192.0.2.10"}, {"port", 19420}, {"class", "lan"}});
    b.push_back({{"ip", 9}});
    json a = unique_binding_addresses(b);
    CHECK(a.is_array() && a.size() == 2 && a[0] == "192.0.2.10" && a[1] == "100.64.1.2");
    CHECK(unique_binding_addresses(json::object()).is_array());
}

// ---------------------------------------------------------------- real ApprovalBook through the admin words
static void approval_book_rpc() {
    Fx fx;
    std::vector<json> pairing_events;
    std::vector<std::string> paired_events, dropped_events;
    ApprovalBook::Env env;
    env.auth = &fx.auth;
    env.core_id = CORE_ID;
    env.pairing_event = [&](const json& j) { pairing_events.push_back(j); };
    env.device_paired = [&](const std::string& id) { paired_events.push_back(id); };
    env.drop_device = [&](const std::string& id) { dropped_events.push_back(id); };
    ApprovalBook book(std::move(env));
    fx.approval_source = &book;
    fx.build();

    auto field = [](const json& j, const char* k) -> std::string {
        return j.is_object() && j.contains(k) && j[k].is_string() ? j[k].get<std::string>() : std::string();
    };
    auto find_event = [&](const char* change, const std::string& id) {
        json out;
        for (auto& e : pairing_events)
            if (field(e, "change") == change && field(e, "request_id") == id) { out = e; break; }
        return out;
    };
    auto has_event = [&](const char* change, const std::string& id) {
        for (auto& e : pairing_events)
            if (field(e, "change") == change && field(e, "request_id") == id) return true;
        return false;
    };

    EVP_PKEY* key = p256_generate();
    CHECK(key != nullptr);
    if (!key) { fx.rpc.reset(); fx.approval_source = nullptr; return; }
    Bytes spki = pkey_spki_der(key);
    CHECK(spki.size() == 91);
    Bytes exporter(32, 0x5a);
    auto request_shown = [&](uint64_t conn, const std::string& source, const std::string& name, const std::string& platform,
                             std::string& id, json& data, Bytes& sas_key) -> std::string {
        Bytes nonce = random_bytes(32);
        Bytes commit = pair_commit(nonce);
        data = json::object();
        std::string err = book.request(conn, source, "lan", spki, commit, name, platform, data);
        if (!err.empty()) return err;
        id = field(data, "request_id");
        if (id.empty()) return "no_request_id";
        Bytes sig = ecdsa_sign_sha256(key, pair_reveal_msg(exporter, CORE_ID, nonce));
        err = book.reveal(conn, id, nonce, sig, exporter);
        if (!err.empty()) return err;
        auto core_nonce = base64url_decode(field(data, "core_nonce"));
        if (!core_nonce || core_nonce->size() != 32) return "bad_core_nonce";
        sas_key = pair_sas_key(exporter, CORE_ID, spki, nonce, *core_nonce);
        return "";
    };

    // request -> reveal -> list -> approve: device row created and pairing events emitted.
    {
        std::string id; json data; Bytes sas_key;
        CHECK(request_shown(101, "v4:0a00000b", "Galaxy S26", "android", id, data, sas_key).empty());
        CHECK(pair_sas(sas_key).size() == 6);
        CHECK(has_event("requested", id));
        json ev = find_event("requested", id);
        CHECK(field(ev, "sas") == pair_sas(sas_key) && field(ev, "name") == "Galaxy S26" &&
              field(ev, "platform") == "android" && field(ev, "peer_class") == "lan");
        auto pending = book.list();
        CHECK(pending.size() == 1 && pending[0].request_id == id && pending[0].sas == pair_sas(sas_key) &&
              pending[0].name == "Galaxy S26" && pending[0].platform == "android" && pending[0].peer_class == "lan" &&
              pending[0].expires_in_sec > 0 && pending[0].expires_in_sec <= 120);
        AdminReply list = fx.call("admin", "admin.pairing.requests", json::object());
        CHECK(list.result == "ok");
        bool listed = false;
        if (list.data.is_object() && list.data.contains("requests") && list.data["requests"].is_array()) {
            for (auto& r : list.data["requests"])
                if (field(r, "request_id") == id && field(r, "sas") == pair_sas(sas_key) && field(r, "name") == "Galaxy S26" &&
                    field(r, "platform") == "android" && field(r, "peer_class") == "lan")
                    listed = true;
        }
        CHECK(listed);
        AdminReply ap = fx.call("admin", "admin.pairing.approve", {{"request_id", id}, {"role", "admin"}});
        CHECK(ap.result == "ok");
        std::string dev_id = field(ap.data, "device_id");
        CHECK(dev_id.size() == 26 && is_id26(dev_id));
        auto row = fx.auth.device(dev_id);
        CHECK(row && row->role == Role::Admin && row->name && *row->name == "Galaxy S26" &&
              row->platform && *row->platform == "android");
        CHECK(has_event("approved", id));
        CHECK(paired_events.size() == 1 && paired_events[0] == dev_id);
        CHECK(book.list().empty());
        ApprovalOutcome out = book.take_outcome(101);
        CHECK(out.kind == ApprovalOutcome::Approved && out.device_id == dev_id && out.role == Role::Admin &&
              !out.token.empty() && !out.server_proof.empty());
    }

    // deny -> second deny not_found, denied event, outcome Denied.
    {
        std::string id; json data; Bytes sas_key;
        CHECK(request_shown(102, "v4:0a00000c", "Old phone", "ios", id, data, sas_key).empty());
        AdminReply d1 = fx.call("admin", "admin.pairing.deny", {{"request_id", id}});
        CHECK(d1.result == "ok");
        AdminReply d2 = fx.call("admin", "admin.pairing.deny", {{"request_id", id}});
        CHECK(d2.result == "refused" && d2.code == "not_found");
        CHECK(has_event("denied", id));
        CHECK(book.list().empty());
        ApprovalOutcome out = book.take_outcome(102);
        CHECK(out.kind == ApprovalOutcome::Denied);
    }

    // unknown id: approve and deny both not_found.
    {
        std::string nobody = "00000000000000000000000000";
        AdminReply a = fx.call("admin", "admin.pairing.approve", {{"request_id", nobody}, {"role", "listener"}});
        CHECK(a.result == "refused" && a.code == "not_found");
        AdminReply d = fx.call("admin", "admin.pairing.deny", {{"request_id", nobody}});
        CHECK(d.result == "refused" && d.code == "not_found");
    }

    // approve with a DB write fault -> busy; request stays shown and no row is created.
    {
        std::string id; json data; Bytes sas_key;
        CHECK(request_shown(103, "v4:0a00000d", "Tablet", "linux", id, data, sas_key).empty());
        std::size_t before = fx.auth.devices().size();
        AuthDb::write_fault_hook() = [](const char* op) { return std::strcmp(op, "add_device") == 0; };
        AdminReply busy = fx.call("admin", "admin.pairing.approve", {{"request_id", id}});
        AuthDb::write_fault_hook() = nullptr;
        CHECK(busy.result == "refused" && busy.code == "busy");
        CHECK(fx.auth.devices().size() == before);
        auto pending = book.list();
        CHECK(pending.size() == 1 && pending[0].request_id == id);
        AdminReply retry = fx.call("admin", "admin.pairing.approve", {{"request_id", id}});
        CHECK(retry.result == "ok" && is_id26(field(retry.data, "device_id")));
    }

    fx.rpc.reset();
    fx.approval_source = nullptr;
    pkey_free(key);
}

// ---------------------------------------------------------------- app host rules (W-05 Part A)
static void app_host_words() {
    std::string dir = make_dir();
    mkd(dir + "/backups");
    {
        Core core;
        core.cfg.config_dir = dir;
        core.cfg.host_type = "app";
        CHECK(core.auth.open(dir + "/auth.db", dir + "/backups"));
        CHECK(core.claimed());   // app host is claimed even with an empty auth.db
        AdminServer admin(core);
        json co = admin.handle({{"cmd", "claim.open"}});
        CHECK(co["ok"] == false && co["error"] == "unsupported");
    }
    rm_rf(dir);

    {
        Fx fx;
        fx.host_type = "app";
        fx.build();
        AdminReply tr = fx.call("owner", "admin.devices.set_role", {{"device_id", V1ADMIN}, {"role", "owner"}});
        CHECK(tr.result == "refused" && tr.code == "forbidden");
        CHECK(fx.auth.device(V1ADMIN)->role == Role::Admin);
        json sr = *fx.rpc->socket_command({{"cmd", "devices.set_role"}, {"device_id", V1ADMIN}, {"role", "owner"}});
        CHECK(sr["ok"] == false && sr["error"] == "forbidden");
        CHECK(fx.auth.device(V1ADMIN)->role == Role::Admin);
    }

    {
        Fx fx;
        fx.host_type = "app";
        fx.folders.locked = true;
        fx.build();
        fx.nas();
        AdminReply b = fx.call("admin", "admin.folders.browse", json::object());
        CHECK(b.result == "refused" && b.code == "locked");
        AdminReply c = fx.call("admin", "admin.folders.candidates", json::object());
        CHECK(c.result == "refused" && c.code == "locked");
        // Headless hosts keep browsing even when the roots are locked.
        Fx h;
        h.folders.locked = true;
        h.build();
        h.nas();
        CHECK(h.call("admin", "admin.folders.browse", json::object()).result == "ok");
        CHECK(h.call("admin", "admin.folders.candidates", json::object()).result == "ok");
    }
}

static void socket_pairing_words() {
    std::string dir = make_dir();
    mkd(dir + "/backups");
    Core core;
    core.cfg.config_dir = dir;
    core.cfg.serve_enabled = true;
    core.cfg.host_type = "app";
    core.cfg.port = 19420;
    CHECK(core.auth.open(dir + "/auth.db", dir + "/backups"));
    core.core_id = CORE_ID;
    core.server = std::make_unique<Server>(core);
    AdminServer admin(core);

    // well_typed: every key except keys/values must be a string; wrong types never crash.
    struct KeyCase { const char* key; json base; };
    const std::vector<KeyCase> kc = {
        {"request_id", {{"cmd", "pairing.approve"}, {"request_id", "00000000000000000000000000"}}},
        {"role", {{"cmd", "pair.open"}, {"role", "listener"}}},
        {"cmd", {{"cmd", "status"}}},
        {"device_id", {{"cmd", "devices.revoke"}, {"device_id", "00000000000000000000000000"}}},
    };
    const json bad_values[] = {json(5), json(nullptr), json(true), json::array(), json::object()};
    for (const auto& c : kc) {
        for (const auto& bad : bad_values) {
            json req = c.base;
            req[c.key] = bad;
            CHECK(!well_typed(req));
            json r = admin.handle(req);
            CHECK(r.is_object() && r["ok"] == false && r["error"] == "bad_request");
        }
    }
    CHECK(well_typed(json{{"cmd", "pairing.requests"}}));
    CHECK(well_typed(json{{"cmd", "settings.get"}, {"keys", json::array()}}));
    CHECK(!well_typed(json::array()));
    CHECK(admin.handle(json(5))["error"] == "bad_request");

    // devices.list keeps last_seen_at and adds last_seen_ms and online.
    const std::string dev_id = "8r8r8r8r8r8r8r8r8r8r8r8r8r";
    CHECK(core.auth.add_device(dev_id, Bytes{1, 2, 3}, "h", Role::Listener, std::string("Phone"), std::string("android"), nullptr, false));
    CHECK(core.auth.bump_session(dev_id) > 0);
    json dl = admin.handle({{"cmd", "devices.list"}});
    CHECK(dl["ok"] == true && dl["devices"].is_array() && dl["devices"].size() == 1);
    if (dl["devices"].is_array() && dl["devices"].size() == 1) {
        const json& d = dl["devices"][0];
        CHECK(d["device_id"] == dev_id && d["role"] == "listener" && d["online"] == false);
        CHECK(d["last_seen_at"].is_number_integer() && d["last_seen_at"].get<int64_t>() > 0);
        CHECK(d["last_seen_ms"].is_number_integer() && d["last_seen_ms"].get<int64_t>() == d["last_seen_at"].get<int64_t>() * 1000);
    }

    // pair.open optional role and pair.close was_open.
    json pbad = admin.handle({{"cmd", "pair.open"}, {"role", "owner"}});
    CHECK(pbad["ok"] == false && pbad["error"] == "bad_request");
    json popen = admin.handle({{"cmd", "pair.open"}, {"role", "listener"}});
    CHECK(popen["ok"] == true && popen["code"].is_string() && popen["expires_in_sec"].is_number_integer());
    CHECK(core.server->pairing_status()["open"] == true);
    json pclose = admin.handle({{"cmd", "pair.close"}});
    CHECK(pclose["ok"] == true && pclose["was_open"] == true);
    json pclose2 = admin.handle({{"cmd", "pair.close"}});
    CHECK(pclose2["ok"] == true && pclose2["was_open"] == false);
    json pdef = admin.handle({{"cmd", "pair.open"}});   // default role stays admin
    CHECK(pdef["ok"] == true && pdef["code"].is_string());
    CHECK(admin.handle({{"cmd", "pair.close"}})["was_open"] == true);

    // pairing.requests / pairing.approve (default listener, explicit admin) / pairing.deny.
    ApprovalBook& book = core.server->approvals();
    EVP_PKEY* key = p256_generate();
    CHECK(key != nullptr);
    if (key) {
        Bytes spki = pkey_spki_der(key);
        Bytes exporter(32, 0x33);
        auto make_request = [&](uint64_t conn, const std::string& source, const std::string& name, std::string& id_out) -> bool {
            Bytes nonce = random_bytes(32);
            Bytes commit = pair_commit(nonce);
            json data;
            if (!book.request(conn, source, "lan", spki, commit, name, "android", data).empty()) return false;
            id_out = data.value("request_id", "");
            if (id_out.empty()) return false;
            Bytes sig = ecdsa_sign_sha256(key, pair_reveal_msg(exporter, CORE_ID, nonce));
            return book.reveal(conn, id_out, nonce, sig, exporter).empty();
        };

        std::string id1;
        CHECK(make_request(101, "v4:0a000011", "Default phone", id1));
        json reqs = admin.handle({{"cmd", "pairing.requests"}});
        CHECK(reqs["ok"] == true && reqs["requests"].is_array());
        bool listed = false;
        if (reqs["requests"].is_array())
            for (auto& r : reqs["requests"])
                if (r.value("request_id", "") == id1 && r.value("name", "") == "Default phone" &&
                    r.value("platform", "") == "android" && r.value("peer_class", "") == "lan" &&
                    r.contains("sas") && r.contains("expires_in_sec"))
                    listed = true;
        CHECK(listed);

        json appr = admin.handle({{"cmd", "pairing.approve"}, {"request_id", id1}});
        CHECK(appr["ok"] == true && appr["device_id"].is_string());
        if (appr["device_id"].is_string()) {
            auto row = core.auth.device(appr["device_id"].get<std::string>());
            CHECK(row && row->role == Role::Listener && row->name && *row->name == "Default phone");
        }

        std::string id2;
        CHECK(make_request(102, "v4:0a000012", "Admin phone", id2));
        json appr2 = admin.handle({{"cmd", "pairing.approve"}, {"request_id", id2}, {"role", "admin"}});
        CHECK(appr2["ok"] == true && appr2["device_id"].is_string());
        if (appr2["device_id"].is_string()) {
            auto row = core.auth.device(appr2["device_id"].get<std::string>());
            CHECK(row && row->role == Role::Admin);
        }

        json nf = admin.handle({{"cmd", "pairing.approve"}, {"request_id", "00000000000000000000000000"}});
        CHECK(nf["ok"] == false && nf["error"] == "not_found");
        json badid = admin.handle({{"cmd", "pairing.approve"}, {"request_id", "not-an-id"}});
        CHECK(badid["ok"] == false && badid["error"] == "bad_request");
        json badrole = admin.handle({{"cmd", "pairing.approve"}, {"request_id", id2}, {"role", "owner"}});
        CHECK(badrole["ok"] == false && badrole["error"] == "bad_request");
        json missing = admin.handle({{"cmd", "pairing.approve"}});
        CHECK(missing["ok"] == false && missing["error"] == "bad_request");

        std::string id3;
        CHECK(make_request(103, "v4:0a000013", "Deny phone", id3));
        json d1 = admin.handle({{"cmd", "pairing.deny"}, {"request_id", id3}});
        CHECK(d1["ok"] == true);
        json d2 = admin.handle({{"cmd", "pairing.deny"}, {"request_id", id3}});
        CHECK(d2["ok"] == false && d2["error"] == "not_found");
        json dbad = admin.handle({{"cmd", "pairing.deny"}, {"request_id", "short"}});
        CHECK(dbad["ok"] == false && dbad["error"] == "bad_request");
        json dmissing = admin.handle({{"cmd", "pairing.deny"}});
        CHECK(dmissing["ok"] == false && dmissing["error"] == "bad_request");
        pkey_free(key);
    }

    // Without a server (serving disabled) the new words answer serve_disabled.
    Core no_srv;
    no_srv.cfg.config_dir = dir;
    AdminServer no_admin(no_srv);
    CHECK(no_admin.handle({{"cmd", "pairing.requests"}})["error"] == "serve_disabled");
    CHECK(no_admin.handle({{"cmd", "pairing.approve"}, {"request_id", "00000000000000000000000000"}})["error"] == "serve_disabled");
    CHECK(no_admin.handle({{"cmd", "pairing.deny"}, {"request_id", "00000000000000000000000000"}})["error"] == "serve_disabled");
    CHECK(no_admin.handle({{"cmd", "pair.close"}})["error"] == "serve_disabled");
    CHECK(no_admin.handle({{"cmd", "pair.open"}})["error"] == "serve_disabled");

    rm_rf(dir);
}

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: %s <tests/contract>\n", argv[0]); return 2; }
    std::string d = argv[1];
    json words, messages, pv;
    if (!load(d + "/words.json", words) || !load(d + "/messages.json", messages) || !load(d + "/pairing_vectors.json", pv)) {
        std::fprintf(stderr, "cannot read the contract vectors in %s\n", d.c_str());
        return 2;
    }
    if (g_root) std::printf("note: running as root, the unreadable-folder cases are skipped\n");
    table_parity(words);
    format_cases(pv);
    vector_cases(words, messages);
    roles();
    migration();
    browse();
    unstorable_names();
    browse_bases();
    owner_races(400);
    browse_swap(3000);
    write_failures();
    local_run_status();
    socket_words();
    settings_store();
    backups();
    events_told();
    config_max_stream_devices();
    max_stream_devices_limit();
    network_devices_list_has_no_playing();
    socket_devices_rename_and_wrong_types();
    playing_track_lifecycle();
    status_addresses_helper();
    approval_book_rpc();
    app_host_words();
    socket_pairing_words();
    std::printf("admin rpc tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
