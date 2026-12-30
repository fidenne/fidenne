// SPDX-License-Identifier: GPL-3.0-only
#include "admin_rpc.hpp"
#include "core.hpp"
#include "diag.hpp"
#include "server.hpp"
#include "common/log.hpp"
#include "common/util.hpp"
#include "library/probe.hpp"
#include "platform/fspath.hpp"
#include "utf8proc.h"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "platform/files.hpp"
#ifdef _WIN32
#include <psapi.h>
#endif
#ifndef _WIN32
#include <dirent.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <unistd.h>
#endif

#ifndef FIDENNE_BUILD_ID
#define FIDENNE_BUILD_ID "unknown"
#endif

namespace fidenne {

namespace {

// The admin.1 session words of tests/contract/words.json (name, min_role, args, one_of), copied
// verbatim. The contract test (tests/admin_rpc_tests.cpp) checks this copy against the file.
const char* kWordSpec = R"SPEC([
 {"name":"admin.status","min_role":"admin","args":{}},
 {"name":"admin.health","min_role":"admin","args":{}},
 {"name":"admin.folders.list","min_role":"admin","args":{}},
 {"name":"admin.folders.candidates","min_role":"admin","args":{"refresh":{"type":"bool","required":false}}},
 {"name":"admin.folders.browse","min_role":"admin","args":{"dir_id":{"type":"str","required":false,"format":"id26"}}},
 {"name":"admin.folders.add","min_role":"admin","args":{"cand_id":{"type":"str","required":false,"format":"id26"},"dir_id":{"type":"str","required":false,"format":"id26"}},"one_of":["cand_id","dir_id"]},
 {"name":"admin.folders.remove","min_role":"admin","args":{"root_id":{"type":"str","required":true,"format":"id26"}}},
 {"name":"admin.rescan","min_role":"admin","args":{"root_id":{"type":"str","required":false,"format":"id26"},"full":{"type":"bool","required":false}}},
 {"name":"admin.devices.list","min_role":"admin","args":{}},
 {"name":"admin.devices.rename","min_role":"admin","args":{"device_id":{"type":"str","required":true,"format":"id26"},"name":{"type":"str","required":true,"format":"name"}}},
 {"name":"admin.devices.set_role","min_role":"admin","args":{"device_id":{"type":"str","required":true,"format":"id26"},"role":{"type":"str","required":true,"enum":["owner","admin","listener"]}}},
 {"name":"admin.devices.revoke","min_role":"admin","args":{"device_id":{"type":"str","required":true,"format":"id26"}}},
 {"name":"admin.pairing.open","min_role":"admin","args":{"ttl_sec":{"type":"int","required":false,"min":30,"max":300},"role":{"type":"str","required":false,"enum":["admin","listener"]}}},
 {"name":"admin.pairing.close","min_role":"admin","args":{}},
 {"name":"admin.pairing.requests","min_role":"admin","args":{}},
 {"name":"admin.pairing.approve","min_role":"admin","args":{"request_id":{"type":"str","required":true,"format":"id26"},"role":{"type":"str","required":false,"enum":["admin","listener"]}}},
 {"name":"admin.pairing.deny","min_role":"admin","args":{"request_id":{"type":"str","required":true,"format":"id26"}}},
 {"name":"admin.settings.get","min_role":"admin","args":{"keys":{"type":"str_list","required":false,"enum":["name","bind_mode","discovery","status_page","max_streams","max_transcodes","rescan_interval_min","art_cache_mb"],"min_items":1,"max_items":8}}},
 {"name":"admin.settings.set","min_role":"admin","args":{"values":{"type":"object","required":true,"of":"settings"}}},
 {"name":"admin.diag.export","min_role":"admin","args":{}},
 {"name":"admin.backup.status","min_role":"admin","args":{}},
 {"name":"device.forget","min_role":"listener","args":{}}
])SPEC";

// words.json "settings": the admin.settings keys, their schema and defaults.
const char* kSettingsSpec = R"SPEC({
  "name":{"type":"str","format":"core_name","default_headless":"FIDENNE Core","default_app":"FIDENNE Core","restart_required":false},
  "bind_mode":{"type":"str","enum":["lan_and_tailscale","lan_only"],"default_headless":"lan_and_tailscale","default_app":"lan_and_tailscale","restart_required":false},
  "discovery":{"type":"bool","default_headless":true,"default_app":false,"restart_required":false},
  "status_page":{"type":"bool","default_headless":true,"default_app":false,"restart_required":false},
  "max_streams":{"type":"int","min":1,"max":16,"default_headless":4,"default_app":2,"restart_required":false},
  "max_transcodes":{"type":"int","min":1,"max":8,"default_headless":2,"default_app":1,"restart_required":false},
  "rescan_interval_min":{"type":"int","min":0,"max":10080,"not_between":[1,4],"default_headless":360,"default_app":360,"restart_required":false},
  "art_cache_mb":{"type":"int","min":16,"max":4096,"default_headless":512,"default_app":512,"restart_required":false}
})SPEC";

const json& word_table() {
    static const json t = [] {
        json m = json::object();
        json j = json::parse(kWordSpec, nullptr, false);
        if (j.is_array())
            for (auto& w : j) if (w.is_object() && w.contains("name") && w["name"].is_string()) m[w["name"].get<std::string>()] = w;
        return m;
    }();
    return t;
}

// Network setting key -> settings store key. "name" has no SettingKey (string value).
struct NetKey { const char* name; int key; };
constexpr int kNameKey = -1;
const NetKey kNetKeys[] = {
    {"name", kNameKey},
    {"bind_mode", int(SettingKey::BindMode)},
    {"discovery", int(SettingKey::MdnsEnabled)},
    {"status_page", int(SettingKey::StatusPageEnabled)},
    {"max_streams", int(SettingKey::MaxStreams)},
    {"max_transcodes", int(SettingKey::MaxTranscodes)},
    {"rescan_interval_min", int(SettingKey::RescanIntervalMin)},
    {"art_cache_mb", int(SettingKey::ArtCacheMb)},
};
const NetKey* net_key(const std::string& n) {
    for (auto& k : kNetKeys) if (n == k.name) return &k;
    return nullptr;
}

// The environment variable that locks a key (config.cpp). discovery: the legacy alias when only it is set.
std::string env_name(const NetKey& k) {
    switch (k.key) {
        case int(SettingKey::BindMode): return "FIDENNE_BIND_MODE";
        case int(SettingKey::MdnsEnabled):
            return (!std::getenv("FIDENNE_MDNS_ENABLED") && std::getenv("FIDENNE_BONJOUR_ENABLED")) ? "FIDENNE_BONJOUR_ENABLED" : "FIDENNE_MDNS_ENABLED";
        case int(SettingKey::StatusPageEnabled): return "FIDENNE_STATUS_PAGE_ENABLED";
        case int(SettingKey::MaxStreams): return "FIDENNE_MAX_STREAMS";
        case int(SettingKey::MaxTranscodes): return "FIDENNE_MAX_TRANSCODES";
        case int(SettingKey::RescanIntervalMin): return "FIDENNE_RESCAN_INTERVAL_MIN";
        case int(SettingKey::ArtCacheMb): return "FIDENNE_ART_CACHE_MB";
        default: return std::string();
    }
}

json setting_json(const EffectiveSettings& e, const NetKey& k) {
    switch (k.key) {
        case kNameKey: return e.name;
        case int(SettingKey::BindMode): return e.bind_mode == BindMode::LanOnly ? "lan_only" : "lan_and_tailscale";
        case int(SettingKey::MdnsEnabled): return e.mdns_enabled;
        case int(SettingKey::StatusPageEnabled): return e.status_page_enabled;
        case int(SettingKey::MaxStreams): return e.max_streams;
        case int(SettingKey::MaxTranscodes): return e.max_transcodes;
        case int(SettingKey::RescanIntervalMin): return e.rescan_interval_min;
        case int(SettingKey::ArtCacheMb): return e.art_cache_mb;
        default: return nullptr;
    }
}

// ---- argument schema (PROTOCOL.md §5.2), same rules as tests/contract_tests.cpp ----
bool is_id26(const std::string& s) {
    if (s.size() != 26) return false;
    for (char c : s) {
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z');
        if (!ok || c == 'i' || c == 'l' || c == 'o' || c == 'u') return false;
    }
    return true;
}

bool name_rules(const std::string& s, size_t max_cp) {
    if (s.empty() || !utf8_valid(s)) return false;
    auto n = utf8_nfc(s);
    if (!n || *n != s) return false;
    size_t cp = utf8_codepoints(s);
    if (cp < 1 || cp > max_cp) return false;
    const auto* p = reinterpret_cast<const utf8proc_uint8_t*>(s.data());
    utf8proc_ssize_t left = utf8proc_ssize_t(s.size());
    while (left > 0) {
        utf8proc_int32_t c = 0;
        utf8proc_ssize_t k = utf8proc_iterate(p, left, &c);
        if (k <= 0) return false;
        utf8proc_category_t cat = utf8proc_category(c);
        if (cat == UTF8PROC_CATEGORY_CC || cat == UTF8PROC_CATEGORY_CF || cat == UTF8PROC_CATEGORY_ZL || cat == UTF8PROC_CATEGORY_ZP) return false;
        p += k;
        left -= k;
    }
    return true;
}

std::vector<std::string> str_list(const json& j, const char* k) {
    std::vector<std::string> v;
    if (j.is_object() && j.contains(k) && j[k].is_array())
        for (auto& e : j[k]) if (e.is_string()) v.push_back(e.get<std::string>());
    return v;
}
bool in(const std::vector<std::string>& v, const std::string& s) { return std::find(v.begin(), v.end(), s) != v.end(); }
std::string jstr(const json& j, const char* k) {
    return j.is_object() && j.contains(k) && j[k].is_string() ? j[k].get<std::string>() : std::string();
}

bool format_ok(const std::string& fmt, const std::string& v) {
    if (fmt.empty()) return true;
    if (fmt == "id26") return is_id26(v);
    if (fmt == "name") return name_rules(v, 64);
    if (fmt == "core_name") return name_rules(v, 64) && v.size() <= 63;
    return false;   // a format this server does not know never passes
}

bool scalar_ok(const json& spec, const json& v) {
    std::string t = jstr(spec, "type");
    if (t == "str") {
        if (!v.is_string()) return false;
        const std::string& s = v.get_ref<const std::string&>();
        size_t maxb = spec.contains("max_bytes") && spec["max_bytes"].is_number_unsigned() ? spec["max_bytes"].get<size_t>() : 512;
        if (s.size() > maxb) return false;
        if (spec.contains("enum") && !in(str_list(spec, "enum"), s)) return false;
        return format_ok(jstr(spec, "format"), s);
    }
    if (t == "int") {
        if (!v.is_number_integer()) return false;
        int64_t x = v.get<int64_t>();
        if (spec.contains("min") && x < spec["min"].get<int64_t>()) return false;
        if (spec.contains("max") && x > spec["max"].get<int64_t>()) return false;
        if (spec.contains("not_between") && spec["not_between"].is_array() && spec["not_between"].size() == 2 &&
            x >= spec["not_between"][0].get<int64_t>() && x <= spec["not_between"][1].get<int64_t>()) return false;
        return true;
    }
    if (t == "bool") return v.is_boolean();
    return false;
}

bool arg_ok(const json& spec, const json& v) {
    std::string t = jstr(spec, "type");
    if (t == "str_list") {
        if (!v.is_array()) return false;
        size_t mn = spec.value("min_items", size_t(0)), mx = spec.value("max_items", size_t(64));
        if (v.size() < mn || v.size() > mx) return false;
        auto en = str_list(spec, "enum");
        std::set<std::string> seen;
        for (auto& e : v) {
            if (!e.is_string()) return false;
            const std::string& s = e.get_ref<const std::string&>();
            if (!en.empty() && !in(en, s)) return false;
            if (!seen.insert(s).second) return false;
        }
        return true;
    }
    if (t == "object") {
        if (!v.is_object() || v.empty() || jstr(spec, "of") != "settings") return false;
        const json& st = AdminRpc::settings_spec();
        for (auto& [k, x] : v.items()) {
            if (!st.contains(k)) return false;
            if (!scalar_ok(st[k], x)) return false;
        }
        return true;
    }
    return scalar_ok(spec, v);
}

// ---- small helpers ----
AdminReply refused(const std::string& code) { AdminReply r; r.result = "refused"; r.code = code; return r; }
AdminReply ok(json d, const char* result = "ok") { AdminReply r; r.result = result; r.data = std::move(d); return r; }

std::string S(const json& a, const char* k) { return jstr(a, k); }
bool B(const json& a, const char* k, bool d) { return a.is_object() && a.contains(k) && a[k].is_boolean() ? a[k].get<bool>() : d; }
int64_t I(const json& a, const char* k, int64_t d) { return a.is_object() && a.contains(k) && a[k].is_number_integer() ? a[k].get<int64_t>() : d; }

std::string base_name(const std::string& p) {
    if (p.empty()) return p;
    std::string s = p;
#ifdef _WIN32
    std::replace(s.begin(), s.end(), '\\', '/');
    if (s.rfind("//?/UNC/", 0) == 0) s = "//" + s.substr(8);
    else if (s.rfind("//?/", 0) == 0) s.erase(0, 4);
    // Neither drive nor UNC share roots have a safe leaf label.
    if (s.size() >= 2 && s[1] == ':' && s.find_first_not_of('/', 2) == std::string::npos) return "";
    if (s.rfind("//", 0) == 0) {
        auto share = s.find('/', 2);
        if (share == std::string::npos) return "";
        auto leaf = s.find('/', share + 1);
        if (leaf == std::string::npos || s.find_first_not_of('/', leaf) == std::string::npos) return "";
    }
#endif
    while (s.size() > 1 && s.back() == '/') s.pop_back();
    if (s == "/") return s;
    size_t i = s.rfind('/');
    return i == std::string::npos ? s : s.substr(i + 1);
}
// p is base or lies below it, by the platform's path rules (C-08 fspath).
bool under(const std::string& p, const std::string& base) { return platform::path_same_or_below(p, base); }
std::optional<std::string> real_path(const std::string& p, int* err = nullptr) {
    char buf[PATH_MAX];
    if (!fileops::realpath(p.c_str(), buf)) { if (err) *err = errno; return std::nullopt; }
    return std::string(buf);
}
const char* wire_reason(const std::string& reason) {
    if (reason == "unreachable" || reason == "lost_during_scan") return "unreachable";
    if (reason == "io_error") return "io_error";
    if (reason == "empty_mount" || reason == "empty_root") return "empty";
    if (reason == "moved") return "moved";
    if (reason == "unreadable") return "unreadable";
    return nullptr;
}

void add_offline_reason(json& item, const FolderRoot& r) {
    if (r.state == "offline" || r.state == "unreadable") {
        if (const char* reason = wire_reason(r.reason)) item["reason"] = reason;
    }
}

json opt_ms(const std::optional<int64_t>& v) { return v ? json(*v) : json(nullptr); }

// NAS housekeeping folders and hidden entries are never offered for browsing.
bool skip_entry(const char* n) {
    if (n[0] == '.') return true;   // ., .., hidden, .snapshot
    return !std::strcmp(n, "@eaDir") || !std::strcmp(n, "#recycle") || !std::strcmp(n, "#snapshot") || !std::strcmp(n, "@Recycle") ||
           !std::strcmp(n, "@Recently-Snapshot") || !std::strcmp(n, "lost+found");
}

constexpr int kAudioCap = 10000;
constexpr int kBrowseMaxDirs = 500;
constexpr size_t kChildEntryCap = 20000;   // bound on entries read per child when counting
constexpr size_t kIdCacheMax = 8192;

struct ChildInfo { int64_t audio = 0; bool has_subdirs = false, readable = true; };

// Path of what an open descriptor refers to: the kernel's view of the object, not the string used to
// open it. A confinement check on this cannot be raced by swapping a path component (review M2).
std::optional<std::string> fd_path(int fd) {
#ifdef _WIN32
    return fileops::final_path(fileops::handle(fd));
#else
    char buf[PATH_MAX];
#if defined(__APPLE__)
    if (::fcntl(fd, F_GETPATH, buf) != 0) return std::nullopt;
    return std::string(buf);
#else
    std::string link = "/proc/self/fd/" + std::to_string(fd);
    ssize_t n = ::readlink(link.c_str(), buf, sizeof buf - 1);
    if (n <= 0) return std::nullopt;
    std::string r(buf, size_t(n));
    if (r.empty() || r[0] != '/') return std::nullopt;
    static const std::string kDeleted = " (deleted)";
    if (r.size() > kDeleted.size() && r.compare(r.size() - kDeleted.size(), kDeleted.size(), kDeleted) == 0) return std::nullopt;
    return r;
#endif
#endif
}

// Entry type without following a link (d_type when the file system fills it in).
unsigned char entry_type(int dirfd, const dirent* e) {
#if defined(DT_UNKNOWN) || defined(_WIN32)
    if (e->d_type != DT_UNKNOWN) return e->d_type;
#endif
    fileops::FileStat st{};
    if (fileops::fstatat(dirfd, e->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) return DT_UNKNOWN;
    if (S_ISDIR(st.st_mode)) return DT_DIR;
    if (S_ISLNK(st.st_mode)) return DT_LNK;
    if (S_ISREG(st.st_mode)) return DT_REG;
    return DT_UNKNOWN;
}

// Counts audio files and looks for a sub-folder in an opened directory. Takes ownership of fd.
ChildInfo scan_child_fd(int fd) {
    ChildInfo ci;
    DIR* d = ::fdopendir(fd);
    if (!d) { fileops::close(fd); ci.readable = false; return ci; }
    int dfd = ::dirfd(d);
    size_t n = 0;
    while (dirent* e = ::readdir(d)) {
        if (++n > kChildEntryCap) break;
        if (skip_entry(e->d_name)) continue;
        unsigned char t = entry_type(dfd, e);
        if (t == DT_LNK) {   // counts only: a link is followed to see what it is, nothing is listed or sent
            fileops::FileStat st{};
            if (fileops::fstatat(dfd, e->d_name, &st, 0) == 0) t = S_ISDIR(st.st_mode) ? DT_DIR : DT_REG;
        }
        if (t == DT_DIR) { ci.has_subdirs = true; continue; }
        if (ci.audio < kAudioCap && is_indexed_extension(e->d_name)) ++ci.audio;
    }
    ::closedir(d);
    return ci;
}

bool under_any(const std::string& p, const std::vector<std::string>& bases) {
    for (auto& b : bases) if (under(p, b)) return true;
    return false;
}
// Under a base and not in the Core's own config folder (`cfg`: its realpath, "" when unknown). A base above
// the config folder (a NAS volume that also holds the Core's data) keeps the config folder out (review L3).
bool reachable(const std::string& p, const std::vector<std::string>& bases, const std::string& cfg) {
    return under_any(p, bases) && (cfg.empty() || !under(p, cfg));
}

// Opens a directory (links in `path` are followed once) and returns the realpath of the object that was
// opened. code: not_found | unreadable | outside_base. On success the caller owns fd.
bool open_confined(const std::string& path, const std::vector<std::string>& bases, const std::string& cfg, int& fd,
                   std::string& real, std::string& code) {
    fd = fileops::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) { code = (errno == EACCES || errno == EPERM) ? "unreadable" : "not_found"; return false; }
    auto rp = fd_path(fd);
    if (!rp) { fileops::close(fd); fd = -1; code = "not_found"; return false; }
    if (!reachable(*rp, bases, cfg)) { fileops::close(fd); fd = -1; code = "outside_base"; return false; }
    real = *rp;
    return true;
}

int64_t free_mb(const std::string& dir) {
    struct statvfs s{};
    if (fileops::statvfs(dir.c_str(), &s) != 0) return -1;
    return int64_t(uint64_t(s.f_bavail) * s.f_frsize / (1024 * 1024));
}

#ifdef _WIN32
int64_t rss_bytes() {
    PROCESS_MEMORY_COUNTERS c{};
    return GetProcessMemoryInfo(GetCurrentProcess(), &c, sizeof c) ? int64_t(c.WorkingSetSize) : -1;
}
double self_cpu_sec() {
    FILETIME start, end, kernel, user;
    if (!GetProcessTimes(GetCurrentProcess(), &start, &end, &kernel, &user)) return 0;
    auto ticks = [](FILETIME f) { return uint64_t(f.dwHighDateTime) << 32 | f.dwLowDateTime; };
    return double(ticks(kernel) + ticks(user)) / 1e7;
}
#else
int64_t rss_bytes() {
#ifdef __linux__
    if (auto b = read_file_bounded("/proc/self/statm", 4096)) {
        long long size = 0, res = 0;
        std::string s(b->begin(), b->end());
        if (std::sscanf(s.c_str(), "%lld %lld", &size, &res) == 2) return int64_t(res) * int64_t(::sysconf(_SC_PAGESIZE));
    }
#endif
    rusage ru{};
    ::getrusage(RUSAGE_SELF, &ru);
#ifdef __APPLE__
    return int64_t(ru.ru_maxrss);
#else
    return int64_t(ru.ru_maxrss) * 1024;
#endif
}

double self_cpu_sec() {
    rusage ru{};
    ::getrusage(RUSAGE_SELF, &ru);
    return double(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) + double(ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1e6;
}

#endif
const char* os_name() {
#if defined(__APPLE__)
    return "macos";
#elif defined(_WIN32)
    return "windows";
#else
    return "linux";
#endif
}

// backups/: library-<ms>.db (library.db, db.cpp), auth-<ms>.db and settings-<ms>.json (snapshot_config),
// auth-v<N>-premigration-<ms>.db (AuthDb::open). Only the plain <ms> names rotate.
bool is_rotating(const std::string& n, const char* prefix, const char* suffix) {
    size_t p = std::strlen(prefix), s = std::strlen(suffix);
    if (n.size() != p + 13 + s || n.compare(0, p, prefix) != 0 || n.compare(n.size() - s, s, suffix) != 0) return false;
    for (size_t i = p; i < p + 13; ++i) if (n[i] < '0' || n[i] > '9') return false;
    return true;
}
std::vector<std::string> rotating(const std::string& dir, const char* prefix, const char* suffix) {   // oldest first
    std::vector<std::string> v;
    if (DIR* d = ::opendir(dir.c_str())) {
        while (dirent* e = ::readdir(d)) if (is_rotating(e->d_name, prefix, suffix)) v.push_back(dir + "/" + e->d_name);
        ::closedir(d);
    }
    std::sort(v.begin(), v.end());
    return v;
}

std::string log_id(const std::string& device_id) { return device_id.substr(0, 8); }   // never names (PROTOCOL.md §7.3)

} // namespace

// ================================================================ table
bool AdminRpc::knows(const std::string& cmd) { return word_table().contains(cmd); }

std::vector<std::string> AdminRpc::words() {
    std::vector<std::string> v;
    for (auto& [k, w] : word_table().items()) v.push_back(k);
    return v;
}

json AdminRpc::spec(const std::string& cmd) { return knows(cmd) ? word_table()[cmd] : json(nullptr); }

const json& AdminRpc::settings_spec() {
    static const json s = [] { json j = json::parse(kSettingsSpec, nullptr, false); return j.is_object() ? j : json::object(); }();
    return s;
}

Role AdminRpc::min_role(const std::string& cmd) {
    if (!knows(cmd)) return Role::Owner;
    return role_from_name(jstr(word_table()[cmd], "min_role")).value_or(Role::Owner);
}

bool AdminRpc::args_ok(const std::string& cmd, const json& args) {
    if (!knows(cmd) || !args.is_object()) return false;
    const json& word = word_table()[cmd];
    const json& spec = word["args"];
    for (auto& [k, v] : args.items()) {
        if (!spec.contains(k)) return false;
        if (!arg_ok(spec[k], v)) return false;
    }
    for (auto& [k, s] : spec.items())
        if (s.value("required", false) && !args.contains(k)) return false;
    if (word.contains("one_of")) {
        int n = 0;
        for (auto& k : word["one_of"]) if (k.is_string() && args.contains(k.get<std::string>())) ++n;
        if (n != 1) return false;
    }
    return true;
}

std::string AdminRpc::folder_label(const std::string& path) { return base_name(path); }

bool AdminRpc::valid_name(const std::string& s) { return name_rules(s, 64); }
bool AdminRpc::valid_core_name(const std::string& s) { return name_rules(s, 64) && s.size() <= 63; }

AdminRpc::AdminRpc(AdminEnv env) : env_(std::move(env)) {
    cpu_samples_.push_back({mono_ms(), self_cpu_sec()});
}

std::string AdminRpc::folder_id(const char* kind, const std::string& realpath) const {
    Bytes m = hmac_sha256(env_.secret, std::string(kind) + "\x1f" + realpath);
    return base32_crockford(m.data(), m.size(), true).substr(0, 26);
}

// ================================================================ dispatch
AdminReply AdminRpc::handle(const Caller& c, const std::string& cmd, const json& args) {
    if (!knows(cmd)) return refused("unknown_command");
    if (int(c.role) < int(min_role(cmd))) return refused("forbidden");   // §5.2 step 3
    if (cmd == "admin.status") return status();
    if (cmd == "admin.health") return health();
    if (cmd == "admin.folders.list") return folders_list();
    if (cmd == "admin.folders.candidates") return folders_candidates(args);
    if (cmd == "admin.folders.browse") return folders_browse(args);
    if (cmd == "admin.folders.add") return folders_add(args);
    if (cmd == "admin.folders.remove") return folders_remove(args);
    if (cmd == "admin.rescan") return rescan(args);
    if (cmd == "admin.devices.list") return devices_list(c);
    if (cmd == "admin.devices.rename") return devices_rename(args);
    if (cmd == "admin.devices.set_role") return devices_set_role(c, args);
    if (cmd == "admin.devices.revoke") return devices_revoke(c, args);
    if (cmd == "admin.pairing.open") return pairing_open(args);
    if (cmd == "admin.pairing.close") {
        bool was = env_.server && env_.server->close_pairing();
        return ok({{"was_open", was}});
    }
    if (cmd == "admin.pairing.requests") {
        json a = json::array();
        if (env_.approvals)
            for (auto& r : env_.approvals->list())
                a.push_back({{"request_id", r.request_id}, {"name", r.name}, {"platform", r.platform}, {"sas", r.sas},
                             {"peer_class", r.peer_class}, {"expires_in_sec", r.expires_in_sec}});
        return ok({{"requests", a}});
    }
    if (cmd == "admin.pairing.approve") {
        Role role = role_from_name(S(args, "role")).value_or(Role::Listener);
        std::string device_id;
        std::string code = env_.approvals ? env_.approvals->approve(S(args, "request_id"), role, device_id) : "not_found";
        if (!code.empty()) return refused(code);
        return ok({{"device_id", device_id}});
    }
    if (cmd == "admin.pairing.deny") {
        std::string code = env_.approvals ? env_.approvals->deny(S(args, "request_id")) : "not_found";
        if (!code.empty()) return refused(code);
        return ok(json::object());
    }
    if (cmd == "admin.settings.get") return settings_get(args);
    if (cmd == "admin.settings.set") return settings_set(&c, args);
    if (cmd == "admin.diag.export") {
        if (!env_.server) return refused("busy");
        json d;
        std::string code = env_.server->issue_diag_ticket(c, d);
        if (!code.empty()) return refused(code);
        return ok(d, "accepted");
    }
    if (cmd == "admin.backup.status") return backup_status();
    if (cmd == "device.forget") {
        if (c.role == Role::Owner) return refused("forbidden");   // transfer first
        DbResult res = env_.auth->revoke(c.device_id);           // refuses an owner even if it became one just now
        if (res == DbResult::Forbidden) return refused("forbidden");
        AdminReply r = res == DbResult::Failed ? refused("busy") : ok(json::object());
        if (res == DbResult::Ok) announce_device("revoked", c.device_id);
        r.close_caller_after = true;   // also on busy: the client reconnects and learns the outcome from auth
        log::info("device_forgot", {{"device", log_id(c.device_id)}, {"ok", int64_t(res != DbResult::Failed)}});
        return r;
    }
    return refused("unknown_command");
}

// ================================================================ status / health
int64_t AdminRpc::last_backup_ms() {
    AdminReply b = backup_status();
    const json& ms = b.data["library"]["last_ms"];
    return ms.is_number_integer() ? ms.get<int64_t>() : 0;
}

AdminReply AdminRpc::status() {
    EffectiveSettings e = env_.settings ? env_.settings->effective() : SettingsStore::defaults_for(env_.host_type);
    utsname u{};
    ::uname(&u);
    json addrs = json::array();
    bool serving = env_.server && env_.server->serving();
    if (serving)
        for (auto& a : env_.server->bound_addresses())
            if (a.cls == "lan" || a.cls == "tailscale") addrs.push_back({{"address", a.address}, {"class", a.cls}});
    int64_t lb = last_backup_ms();
    json data = {{"core_id", env_.core_id}, {"name", e.name}, {"version", kVersion}, {"protocol", kProtocolControl},
               {"build", FIDENNE_BUILD_ID}, {"arch", std::string(u.machine)}, {"os", os_name()}, {"host_type", env_.host_type},
               {"uptime_sec", (now_unix_ms() - env_.started_ms) / 1000}, {"serving", serving},
               {"bind_mode", e.bind_mode == BindMode::LanOnly ? "lan_only" : "lan_and_tailscale"}, {"addresses", addrs},
               {"discovery", e.mdns_enabled}, {"status_page", e.status_page_enabled},
               {"schema", {{"library", env_.library_schema}, {"auth", env_.auth ? env_.auth->schema_version() : 0}}},
               {"last_backup_ms", lb > 0 ? json(lb) : json(nullptr)}};
    if (env_.reporting) {
        json report = env_.reporting();
        if (report.is_object()) data["reporting"] = std::move(report);
    }
    return ok(std::move(data));
}

double AdminRpc::cpu_percent() {
    double cpu = self_cpu_sec();
    int64_t now = mono_ms();
    std::lock_guard<std::mutex> g(mu_);
    cpu_samples_.push_back({now, cpu});
    // Keep the newest sample that is at least 60 s old as the baseline (or the oldest one).
    while (cpu_samples_.size() > 2 && now - cpu_samples_[1].mono_ms >= 60000) cpu_samples_.erase(cpu_samples_.begin());
    if (cpu_samples_.size() > 512) cpu_samples_.erase(cpu_samples_.begin() + 1);
    const CpuSample& b = cpu_samples_.front();
    double dt = double(now - b.mono_ms) / 1000.0;
    if (dt < 0.001) return 0.0;
    double pct = std::max(0.0, (cpu - b.cpu_sec) / dt * 100.0);
    return std::round(pct * 10.0) / 10.0;
}

AdminRpc::HealthCounts AdminRpc::health_counts() {
    EffectiveSettings e = env_.settings ? env_.settings->effective() : SettingsStore::defaults_for(env_.host_type);
    HealthCounts c;
    for (auto& r : env_.folders->list()) {
        if (r.state == "offline") ++c.offline;
        else if (r.state == "unreadable") ++c.unreadable;
        else ++c.online;
        c.tracks += r.tracks;
    }
    bool serving = env_.server && env_.server->serving();
    bool has_ts = false, has_any = false;
    if (serving)
        for (auto& a : env_.server->bound_addresses()) { has_any = true; if (a.cls == "tailscale") has_ts = true; }
    c.disk_free_mb = free_mb(env_.config_dir);
    int64_t lb = last_backup_ms();
    int64_t up_ms = now_unix_ms() - env_.started_ms;
    json& w = c.warnings;   // §5.4 names only, in table order
    if (env_.disk_low ? env_.disk_low() : (c.disk_free_mb >= 0 && c.disk_free_mb < 256)) w.push_back("disk_low");
    if (c.offline) w.push_back("root_offline");
    if (c.unreadable) w.push_back("root_unreadable");
    if (serving && e.bind_mode == BindMode::LanAndTailscale && !has_ts) w.push_back("tailscale_unbound");
    if (serving && !has_any) w.push_back("no_listener");
    if ((lb > 0 && now_unix_ms() - lb > 48LL * 3600 * 1000) || (lb == 0 && up_ms > 48LL * 3600 * 1000)) w.push_back("backup_stale");
    if (!env_.config_dir.empty() && !library_put_aside(env_.config_dir + "/library.db").empty()) w.push_back("library_put_aside");
    if (env_.library_damaged && env_.library_damaged()) w.push_back("library_damaged");
    if (std::any_of(env_.library_kept_backups.begin(), env_.library_kept_backups.end(),
                    [&](const std::string& n) { return fileops::access((env_.backup_dir + "/" + n).c_str(), F_OK) == 0; })) w.push_back("library_was_missing");
    if (env_.host_warnings) {
        std::set<std::string> present;
        for (auto& x : w) if (x.is_string()) present.insert(x.get<std::string>());
        for (auto& n : host_warning_names(true))
            if (!n.empty() && present.insert(n).second) w.push_back(n);
    }
    return c;
}

std::vector<std::string> AdminRpc::host_warning_names(bool log_new) {
    if (!env_.host_warnings) return {};
    std::vector<std::string> names = env_.host_warnings();
    if (log_new) {
        std::lock_guard<std::mutex> g(mu_);
        for (const auto& n : names)
            if (!n.empty() && host_logged_.insert(n).second) log::warn("host_check", {{"name", n}});
    }
    return names;
}

AdminReply AdminRpc::health() {
    EffectiveSettings e = env_.settings ? env_.settings->effective() : SettingsStore::defaults_for(env_.host_type);
    HealthCounts c = health_counts();
    return ok({{"roots_online", c.online}, {"roots_offline", c.offline}, {"roots_unreadable", c.unreadable}, {"tracks", c.tracks},
               {"scanning", env_.folders->scanning()},
               {"active_streams", env_.server ? env_.server->active_streams() : 0},
               {"active_transcodes", env_.server ? env_.server->active_transcodes() : 0},
               {"max_streams", e.max_streams}, {"max_transcodes", e.max_transcodes}, {"rss_bytes", rss_bytes()},
               {"cpu_percent", cpu_percent()}, {"config_disk_free_mb", c.disk_free_mb}, {"warnings", c.warnings}});
}

json AdminRpc::health_event() {
    HealthCounts c = health_counts();
    // The event has no unreadable count: it is part of roots_offline; the warning tells them apart.
    return {{"warnings", c.warnings}, {"scanning", env_.folders->scanning()}, {"roots_online", c.online},
            {"roots_offline", c.offline + c.unreadable}, {"active_streams", env_.server ? env_.server->active_streams() : 0}};
}

void AdminRpc::announce_device(const char* change, const std::string& device_id) {
    if (env_.server) env_.server->publish("devices", {{"change", change}, {"device_id", device_id}});
}

// ================================================================ folders
std::string AdminRpc::config_realpath() { return env_.config_dir.empty() ? std::string() : real_path(env_.config_dir).value_or(""); }

// A detection base may also be a locally added root (e.g. ~/Music). Check that it is still
// canonical, but never grant access to a link target. Keep the original path for the fd check.
std::vector<std::string> AdminRpc::base_realpaths() {
    std::vector<std::string> out;
    std::string cfg = config_realpath();
    auto keep = [&](const std::string& b) {
        if (b == "/" || !platform::is_absolute_path(b) || (!cfg.empty() && under(b, cfg)) || in(out, b)) return;
        out.push_back(b);
    };
    for (auto& b : env_.folders->detection_bases())
        if (auto rp = real_path(b); rp && *rp == b) keep(b);
    for (auto& b : env_.folders->root_bases()) keep(b);
    return out;
}

// realpath of `path`, required to be under a base and outside the config folder (symlinks resolved on every call).
std::optional<std::string> AdminRpc::confined_realpath(const std::string& path, std::string& code) {
    int err = 0;
    auto rp = real_path(path, &err);
    if (!rp) { code = (err == EACCES || err == EPERM) ? "unreadable" : "not_found"; return std::nullopt; }
    if (reachable(*rp, base_realpaths(), config_realpath())) return rp;
    code = "outside_base";
    return std::nullopt;
}

AdminReply AdminRpc::folders_list() {
    json a = json::array();
    for (auto& r : env_.folders->list()) {
        a.push_back({{"root_id", r.root_id}, {"label", folder_label(r.path)}, {"state", r.state}, {"tracks", r.tracks},
                     {"last_scan_ms", opt_ms(r.last_scan_ms)}, {"auto_added", r.auto_added}, {"locked", r.locked}});
        add_offline_reason(a.back(), r);
    }
    return ok({{"folders", a}, {"max_folders", kMaxFolders}});
}

AdminReply AdminRpc::folders_candidates(const json& args) {
    if (env_.host_type == "app" && env_.folders && env_.folders->roots_locked()) return refused("locked");
    bool refresh = B(args, "refresh", false);
    if (refresh) {
        std::lock_guard<std::mutex> g(mu_);
        int64_t now = mono_ms();
        if (last_refresh_ms_ >= 0 && now - last_refresh_ms_ < 30000) return refused("rate_limited");
        last_refresh_ms_ = now;
    }
    CandidateList cl = env_.folders->candidates(refresh);
    json a = json::array();
    std::lock_guard<std::mutex> g(mu_);
    if (cand_paths_.size() > kIdCacheMax) cand_paths_.clear();
    for (auto& c : cl.items) {
        std::string id = folder_id("cand", c.path);
        cand_paths_[id] = c.path;
        a.push_back({{"cand_id", id}, {"label", base_name(c.path)}, {"est_tracks", c.est_tracks}, {"readable", c.readable}});
    }
    return ok({{"candidates", a}, {"detecting", cl.detecting}, {"detected_ms", opt_ms(cl.detected_ms)}});
}

AdminReply AdminRpc::folders_browse(const json& args) {
    if (env_.host_type == "app" && env_.folders && env_.folders->roots_locked()) return refused("locked");
    auto bases = base_realpaths();
    const std::string cfg = config_realpath();
    std::string target;           // realpath of the opened folder
    int tfd = -1;                 // the opened folder: everything below is read through it
    bool synthetic = false;       // more than one base: the top level lists the bases themselves
    std::string code;
    if (!args.contains("dir_id")) {
        if (bases.empty()) return refused("not_found");
        if (bases.size() == 1) {
            if (!open_confined(bases[0], bases, cfg, tfd, target, code)) return refused(code);
        } else synthetic = true;
    } else {
        std::string id = S(args, "dir_id"), lex;
        {
            std::lock_guard<std::mutex> g(mu_);
            auto it = dir_paths_.find(id);
            if (it == dir_paths_.end()) return refused("not_found");
            lex = it->second;
        }
        if (lex.empty()) {
            if (bases.size() < 2) return refused("not_found");
            synthetic = true;
        } else {
            if (!confined_realpath(lex, code)) return refused(code);   // a link pointing out: outside_base first
            if (!open_confined(lex, bases, cfg, tfd, target, code)) return refused(code);   // what was really opened
            if (folder_id("dir", target) != id) { fileops::close(tfd); return refused("not_found"); }   // another folder now
        }
    }

    struct Kid { std::string label, lex, rp; ChildInfo ci; };
    std::vector<Kid> kids;
    bool truncated = false;
    int64_t here_audio = 0;       // audio files directly in the opened folder
    if (synthetic) {
        for (auto& b : bases) {
            int bfd = -1;
            std::string br, c2;
            if (!open_confined(b, bases, cfg, bfd, br, c2)) continue;
            kids.push_back({base_name(b), b, br, scan_child_fd(bfd)});
        }
    } else {
        DIR* d = ::fdopendir(tfd);
        if (!d) { fileops::close(tfd); return refused((errno == EACCES || errno == EPERM) ? "unreadable" : "not_found"); }
        int dfd = ::dirfd(d);
        struct Ent { std::string name; unsigned char type; };
        std::vector<Ent> ents;
        size_t seen = 0;
        while (dirent* e = ::readdir(d)) {
            if (skip_entry(e->d_name)) continue;
            unsigned char t = entry_type(dfd, e);
            if (t == DT_DIR || t == DT_LNK) ents.push_back({e->d_name, t});
            else if (t == DT_REG && ++seen <= kChildEntryCap && here_audio < kAudioCap && is_indexed_extension(e->d_name)) ++here_audio;
        }
        std::sort(ents.begin(), ents.end(), [](const Ent& a, const Ent& b) { return a.name < b.name; });
        for (auto& en : ents) {
            // A plain folder is opened without following a link (if it was swapped for one meanwhile, it is
            // skipped); a link is followed once and what it opened must be under a base.
            int cfd = fileops::openat(dfd, en.name.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | (en.type == DT_DIR ? O_NOFOLLOW : 0));
            std::string crp;
            ChildInfo ci;
            if (cfd < 0) {
                if (en.type != DT_DIR || (errno != EACCES && errno != EPERM)) continue;
                crp = target + "/" + en.name;   // an unreadable plain folder: listed, readable:false
                if (!reachable(crp, bases, cfg)) continue;
                ci.readable = false;
            } else {
                auto r = fd_path(cfd);
                if (!r || !reachable(*r, bases, cfg)) { fileops::close(cfd); continue; }   // a link out of the base is never offered
                crp = *r;
                if (int(kids.size()) >= kBrowseMaxDirs) { fileops::close(cfd); truncated = true; break; }
                ci = scan_child_fd(cfd);
            }
            if (int(kids.size()) >= kBrowseMaxDirs) { truncated = true; break; }
            kids.push_back({en.name, target + "/" + en.name, crp, ci});
        }
        ::closedir(d);
    }

    // What the picker needs to dim a row before the add is refused (exists / overlaps / the base itself).
    std::vector<std::pair<std::string, std::string>> roots;   // (realpath, root_id)
    for (auto& r : env_.folders->list()) roots.push_back({real_path(r.path).value_or(r.path), r.root_id});
    std::vector<std::string> walked;
    for (auto& w : env_.folders->walked_bases()) if (auto rp = real_path(w)) walked.push_back(*rp);
    struct Mark { json root_id; bool inside = false, contains = false, addable = false; };
    auto mark = [&](const std::string& rp, bool readable) {
        Mark m;
        m.root_id = nullptr;
        for (auto& [r, id] : roots) {
            if (under(rp, r) && under(r, rp)) m.root_id = id;
            else if (under(rp, r)) m.inside = true;
            else if (under(r, rp)) m.contains = true;
        }
        m.addable = readable && m.root_id.is_null() && !m.inside && !m.contains && !in(walked, rp) && storable_root_path(rp);
        return m;
    };

    json dirs = json::array();
    std::vector<std::pair<std::string, std::string>> reg;
    for (auto& k : kids) {
        std::string id = folder_id("dir", k.rp);
        reg.push_back({id, k.lex});
        Mark m = mark(k.rp, k.ci.readable);
        dirs.push_back({{"dir_id", id}, {"label", k.label}, {"audio_files", k.ci.audio}, {"has_subdirs", k.ci.has_subdirs},
                        {"readable", k.ci.readable}, {"root_id", m.root_id}, {"inside_root", m.inside},
                        {"contains_root", m.contains}, {"addable", m.addable}});
    }
    // Crumbs from the top: [synthetic top (more than one base)] + the base + each folder down to this one.
    // Every crumb's dir_id can be browsed; parent_id is the crumb before this one (null at the top).
    std::string top_id = folder_id("dir", std::string());
    json crumbs = json::array();
    if (bases.size() > 1) { crumbs.push_back({{"dir_id", top_id}, {"label", ""}}); reg.push_back({top_id, std::string()}); }
    if (!synthetic) {
        std::string base;
        for (auto& b : bases) if (under(target, b) && b.size() > base.size()) base = b;
        std::string cur = base;
        while (true) {
            std::string cid = folder_id("dir", cur);
            crumbs.push_back({{"dir_id", cid}, {"label", base_name(cur)}});
            reg.push_back({cid, cur});
            if (cur.size() >= target.size()) break;
            size_t next = target.find('/', cur.size() + (cur == "/" ? 0 : 1));
            cur = next == std::string::npos ? target : target.substr(0, next);
        }
    }
    std::string self_id = synthetic ? top_id : folder_id("dir", target);
    json parent = crumbs.size() >= 2 ? crumbs[crumbs.size() - 2]["dir_id"] : json(nullptr);
    bool here_addable = !synthetic && mark(target, true).addable;
    {
        std::lock_guard<std::mutex> g(mu_);
        if (dir_paths_.size() + reg.size() > kIdCacheMax) dir_paths_.clear();
        for (auto& [id, p] : reg) dir_paths_[id] = p;
    }
    return ok({{"dir_id", self_id}, {"label", synthetic ? std::string() : base_name(target)}, {"parent_id", parent},
               {"dirs", dirs}, {"truncated", truncated}, {"audio_files", here_audio}, {"addable", here_addable}, {"crumbs", crumbs}});
}

std::string AdminRpc::add_root(const std::string& rp, bool confine, std::string& root_id, bool& scan_started) {
    if (env_.folders->roots_locked()) return "locked";
    if (!storable_root_path(rp)) return "unsupported";   // a name that is not UTF-8 or holds a control character
    auto roots = env_.folders->list();
    std::vector<std::string> real;
    for (auto& r : roots) real.push_back(real_path(r.path).value_or(r.path));
    for (auto& r : real) if (r == rp) return "exists";
    for (auto& r : real) if (under(rp, r) || under(r, rp)) return "overlaps";
    if (fileops::access(rp.c_str(), R_OK | X_OK) != 0) return "unreadable";
    if (roots.size() >= size_t(kMaxFolders)) return "limit";
    // confine: a network add (already checked against the bases here; the roots service checks again
    // under its own lock). The shell may add any path.
    std::string code = env_.folders->add(rp, confine, root_id, scan_started);
    if (code.empty()) {
        log::info("folder_added", {{"root", root_id.substr(0, 8)}});
        (void)host_warning_names(true);   // C-10: run host self-checks after a folder change
    }
    return code;
}

AdminReply AdminRpc::folders_add(const json& args) {
    if (env_.folders->roots_locked()) return refused("locked");
    bool by_cand = args.contains("cand_id");
    std::string id = by_cand ? S(args, "cand_id") : S(args, "dir_id"), path;
    {
        std::lock_guard<std::mutex> g(mu_);
        auto& m = by_cand ? cand_paths_ : dir_paths_;
        auto it = m.find(id);
        if (it == m.end() || it->second.empty()) return refused("not_found");
        path = it->second;
    }
    std::string code, real;
    if (!confined_realpath(path, code)) return refused(code);
    int fd = -1;
    if (!open_confined(path, base_realpaths(), config_realpath(), fd, real, code)) return refused(code);   // the folder actually opened
    fileops::close(fd);
    if (folder_id(by_cand ? "cand" : "dir", real) != id) return refused("not_found");
    // A walked base itself (/nas, /srv, ...) is not a music folder: only the folders below it (owner decision 0.2).
    for (auto& w : env_.folders->walked_bases())
        if (auto wr = real_path(w); wr && *wr == real) return refused("outside_base");
    std::string root_id;
    bool started = false;
    code = add_root(real, true, root_id, started);   // the checked realpath, not the request's string
    if (!code.empty()) return refused(code);
    return ok({{"root_id", root_id}, {"scan_started", started}});
}

AdminReply AdminRpc::folders_remove(const json& args) {
    std::string id = S(args, "root_id");
    for (auto& r : env_.folders->list()) {
        if (r.root_id != id) continue;
        if (r.locked || env_.folders->roots_locked()) return refused("locked");
        int64_t removed = 0;
        std::string code = env_.folders->remove(id, removed);
        if (!code.empty()) return refused(code);
        log::info("folder_removed", {{"root", id.substr(0, 8)}, {"tracks", removed}});
        (void)host_warning_names(true);   // C-10: run host self-checks after a folder change
        return ok({{"removed_tracks", removed}});
    }
    return refused("not_found");
}

AdminReply AdminRpc::rescan(const json& args) {
    std::string id = S(args, "root_id");
    if (!id.empty()) {
        bool found = false;
        for (auto& r : env_.folders->list()) {
            if (r.root_id != id) continue;
            found = true;
            if (r.state == "offline") return refused("offline");
        }
        if (!found) return refused("not_found");
    }
    bool started = false;
    std::string code = env_.folders->rescan(id, B(args, "full", false), started);
    if (!code.empty()) return refused(code);
    return ok({{"started", started}});
}

// ================================================================ devices
AdminReply AdminRpc::devices_list(const Caller& c) {
    std::set<std::string> online = env_.server ? env_.server->online_devices() : std::set<std::string>();
    std::map<std::string, std::string> cls = env_.server ? env_.server->online_device_classes() : std::map<std::string, std::string>();
    json a = json::array();
    auto devs = env_.auth->devices();   // by pairing time (created_at, then rowid)
    // Owner first, then admins, then listeners, each by created_ms ascending (PROTOCOL.md §5.3).
    std::stable_sort(devs.begin(), devs.end(), [](const DeviceRow& x, const DeviceRow& y) { return int(x.role) > int(y.role); });
    for (auto& d : devs) {
        if (d.revoked_at) continue;
        a.push_back({{"device_id", d.device_id}, {"name", d.name ? json(*d.name) : json(nullptr)},
                     {"platform", d.platform ? json(*d.platform) : json(nullptr)}, {"role", role_name(d.role)},
                     {"created_ms", d.created_at * 1000}, {"last_seen_ms", d.last_seen_at ? json(d.last_seen_at * 1000) : json(nullptr)},
                     {"online", online.count(d.device_id) > 0}, {"this_device", d.device_id == c.device_id}});
        // Network class of an online device (null when offline): how many drop if bind_mode becomes lan_only.
        auto k = cls.find(d.device_id);
        a.back()["peer_class"] = online.count(d.device_id) ? json(k != cls.end() ? k->second : std::string("other")) : json(nullptr);
    }
    return ok({{"devices", a}});
}

AdminReply AdminRpc::devices_rename(const json& args) {
    std::string id = S(args, "device_id");
    DbResult r = env_.auth->rename(id, S(args, "name"));
    if (r == DbResult::Failed) return refused("busy");
    if (r != DbResult::Ok) return refused("not_found");
    log::info("device_renamed", {{"device", log_id(id)}});
    announce_device("renamed", id);
    return ok(json::object());
}

std::string AdminRpc::set_role(const std::string& caller_id, Role caller_role, const std::string& target, Role role, json& data) {
    if (env_.host_type == "app" && role == Role::Owner) return "forbidden";   // app host: no owner transfer
    auto t = env_.auth->device(target);
    if (!t || t->revoked_at) return "not_found";
    if (role == Role::Owner) {
        if (caller_role != Role::Owner) return "forbidden";   // only the owner gives owner
        std::string prev;
        DbResult r = env_.auth->make_owner(target, caller_id, &prev);   // caller_id empty = shell
        if (r == DbResult::Forbidden) return "forbidden";             // no longer the owner (a concurrent transfer)
        if (r == DbResult::NotFound) return "not_found";
        if (r == DbResult::Failed) return "busy";
        data = {{"role", "owner"}, {"previous_owner", prev.empty() ? json(nullptr) : json(prev)}};
        if (!prev.empty()) log::info("owner_transferred", {{"from", log_id(prev)}, {"to", log_id(target)}});
        announce_device("role_changed", target);
        if (!prev.empty()) announce_device("role_changed", prev);
        return "";
    }
    if (t->role == Role::Owner) return "forbidden";   // the owner is never demoted, by others or itself
    DbResult r = env_.auth->set_role(target, role);
    if (r == DbResult::Forbidden) return "forbidden";   // became the owner meanwhile
    if (r == DbResult::Failed) return "busy";
    if (r != DbResult::Ok) return "not_found";
    if (role == Role::Listener && env_.server) env_.server->restrict_events(target);   // before the event
    announce_device("role_changed", target);
    data = {{"role", role_name(role)}, {"previous_owner", nullptr}};
    log::info("device_role_changed", {{"device", log_id(target)}, {"role", std::string(role_name(role))}});
    return "";
}

AdminReply AdminRpc::devices_set_role(const Caller& c, const json& args) {
    if (env_.host_type == "app" && S(args, "role") == "owner") return refused("forbidden");
    json d;
    std::string code = set_role(c.device_id, c.role, S(args, "device_id"), role_from_name(S(args, "role")).value_or(Role::Listener), d);
    if (!code.empty()) return refused(code);
    return ok(d);
}

AdminReply AdminRpc::devices_revoke(const Caller& c, const json& args) {
    std::string id = S(args, "device_id");
    auto t = env_.auth->device(id);
    if (!t || t->revoked_at) return refused("not_found");
    if (t->role == Role::Owner) return refused("forbidden");   // owner protection (itself included)
    if (id == c.device_id) {   // like device.forget: reply first, then close
        int n = env_.server ? env_.server->device_sockets(id) : 0;
        DbResult res = env_.auth->revoke(id);
        if (res == DbResult::Forbidden) return refused("forbidden");
        if (res == DbResult::NotFound) return refused("not_found");
        AdminReply r = res == DbResult::Failed ? refused("busy") : ok({{"sockets_closed", n}});
        r.close_caller_after = true;
        if (res == DbResult::Ok) announce_device("revoked", id);
        log::info("device_revoked", {{"device", log_id(id)}, {"self", int64_t(1)}, {"ok", int64_t(res == DbResult::Ok)}});
        return r;
    }
    // The owner check above is advisory; AuthDb::revoke refuses the owner inside the UPDATE (a transfer may land in between).
    DbResult res = env_.auth->revoke(id);
    if (res == DbResult::Forbidden) return refused("forbidden");
    if (res == DbResult::NotFound) return refused("not_found");
    int n = env_.server ? env_.server->close_device(id) : 0;   // on a failed write too: the refusal is not silent
    log::info("device_revoked", {{"device", log_id(id)}, {"sockets_closed", int64_t(n)}, {"ok", int64_t(res == DbResult::Ok)}});
    if (res == DbResult::Failed) return refused("busy");
    announce_device("revoked", id);   // after the sockets are closed: the device itself does not hear it
    return ok({{"sockets_closed", n}});
}

// ================================================================ pairing window
AdminReply AdminRpc::pairing_open(const json& args) {
    int ttl = int(I(args, "ttl_sec", 120));
    Role role = role_from_name(S(args, "role")).value_or(Role::Listener);
    if (!env_.server || !env_.server->serving()) return refused("pairing_closed");
    std::string code;
    std::string err = env_.server->open_pairing(ttl, role, code);
    if (!err.empty()) return refused(err);
    std::string addrs;
    int port = env_.server->port();
    for (auto& a : env_.server->bound_addresses()) {
        if (a.cls != "lan") continue;   // code pairing is LAN only (§7.2, §7.4)
        if (!addrs.empty()) addrs += ",";
        addrs += (a.address.find(':') != std::string::npos ? "[" + a.address + "]" : a.address) + ":" + std::to_string(port);
    }
    std::string shown = code.size() == 12 ? code.substr(0, 4) + "-" + code.substr(4, 4) + "-" + code.substr(8, 4) : code;
    return ok({{"code", shown}, {"qr_payload", "fidenne-core://pair?v=1&id=" + env_.core_id + "&c=" + code + "&a=" + addrs},
               {"expires_in_sec", ttl}});
}

// ================================================================ settings
json AdminRpc::settings_values(const std::vector<std::string>& keys) {
    EffectiveSettings e = env_.settings ? env_.settings->effective() : SettingsStore::defaults_for(env_.host_type);
    EffectiveSettings d = SettingsStore::defaults_for(env_.host_type);
    json v = json::object();
    for (auto& k : keys) {
        const NetKey* nk = net_key(k);
        if (!nk) continue;
        bool locked = nk->key != kNameKey && e.locked[nk->key];
        v[k] = {{"value", setting_json(e, *nk)}, {"default", setting_json(d, *nk)}, {"locked", locked},
                {"restart_required", env_.restart_keys.count(k) > 0}};
        if (locked) v[k]["env"] = env_name(*nk);   // which install setting decides it (shown, not a secret)
    }
    return v;
}

AdminReply AdminRpc::settings_get(const json& args) {
    std::vector<std::string> keys = str_list(args, "keys");
    if (!args.contains("keys")) for (auto& k : kNetKeys) keys.push_back(k.name);
    return ok({{"values", settings_values(keys)}});
}

AdminReply AdminRpc::settings_set(const Caller* c, const json& args) {
    if (!env_.settings) return refused("busy");
    const json& values = args["values"];
    std::vector<std::string> keys;
    std::vector<std::pair<SettingKey, int>> ints;
    std::optional<std::string> name;
    EffectiveSettings e = env_.settings->effective();
    for (auto& k : kNetKeys) {   // canonical order
        if (!values.contains(k.name)) continue;
        const json& x = values[k.name];
        keys.push_back(k.name);
        if (k.key == kNameKey) { name = x.get<std::string>(); continue; }
        if (e.locked[k.key]) return refused("locked");   // nothing is applied
        SettingKey sk = SettingKey(k.key);
        int v = 0;
        if (sk == SettingKey::BindMode) v = x.get<std::string>() == "lan_only" ? 1 : 0;
        else if (x.is_boolean()) v = x.get<bool>() ? 1 : 0;
        else v = int(x.get<int64_t>());
        ints.push_back({sk, v});
    }
    if (c && c->over_tailscale && values.contains("bind_mode") && values["bind_mode"] == "lan_only") return refused("self_lockout");
    switch (env_.settings->set_many(ints, name)) {
        case SetResult::Ok: break;
        case SetResult::Locked: return refused("locked");
        case SetResult::Invalid: return refused("bad_request");
        case SetResult::WriteFailed: return refused("busy");
    }
    if (env_.apply_settings) env_.apply_settings(keys);
    (void)host_warning_names(true);   // C-10: run host self-checks after settings apply
    json restart = json::array();
    for (auto& k : keys) if (env_.restart_keys.count(k)) restart.push_back(k);
    std::string joined;
    for (auto& k : keys) joined += (joined.empty() ? "" : ",") + k;
    log::info("settings_changed", {{"keys", log::word(joined)}});   // key names only, never values
    return ok({{"applied", keys}, {"restart_required", restart}});
}

// ================================================================ backups
AdminReply AdminRpc::backup_status() {
    struct Agg { int64_t last = 0; int count = 0; } lib, auth, set;
    if (DIR* d = ::opendir(env_.backup_dir.c_str())) {
        while (dirent* e = ::readdir(d)) {
            std::string n = e->d_name;
            Agg* a = nullptr;
            auto ends = [&](const char* s) { size_t k = std::strlen(s); return n.size() > k && n.compare(n.size() - k, k, s) == 0; };
            if (n.rfind("library-", 0) == 0 && ends(".db")) a = &lib;
            else if (is_rotating(n, "auth-", ".db")) a = &auth;   // not the premigration copies (keep applies to these)
            else if (n.rfind("settings-", 0) == 0 && ends(".json")) a = &set;
            if (!a) continue;
            fileops::FileStat st{};
            if (fileops::stat((env_.backup_dir + "/" + n).c_str(), &st) != 0) continue;
            ++a->count;
            a->last = std::max<int64_t>(a->last, int64_t(st.st_mtime) * 1000);
        }
        ::closedir(d);
    }
    auto j = [](const Agg& a) { return json{{"last_ms", a.last ? json(a.last) : json(nullptr)}, {"count", a.count}}; };
    return ok({{"library", j(lib)}, {"auth", j(auth)}, {"settings", j(set)}, {"keep", kBackupKeep}});
}

void AdminRpc::snapshot_config(AuthDb& auth, const std::string& settings_json, const std::string& backup_dir) {
    mkdirs(backup_dir, 0700);
    char name[64];
    long long now = static_cast<long long>(now_unix_ms());
    std::snprintf(name, sizeof name, "/auth-%013lld.db", now);
    bool a = auth.backup_to(backup_dir + name);
    bool s = true;
    if (auto b = read_file_bounded(settings_json, 64 * 1024)) {
        std::snprintf(name, sizeof name, "/settings-%013lld.json", now);
        s = write_file_atomic(backup_dir + name, b->data(), b->size(), 0600);
    }
    rotate_backups(rotating(backup_dir, "auth-", ".db"), "paired_devices", kBackupKeep);
    auto old = rotating(backup_dir, "settings-", ".json");
    for (size_t i = 0; i + kBackupKeep < old.size(); ++i) fileops::unlink(old[i].c_str());
    log::info(a && s ? "config_backup_ok" : "config_backup_failed");
}

// ================================================================ local admin socket (ADMIN.md §8)
std::optional<json> AdminRpc::socket_command(const json& req) {
    std::string cmd = jstr(req, "cmd");
    auto fail = [](const std::string& code) { return json{{"ok", false}, {"error", code}}; };
    auto out = [&](const AdminReply& r) {
        if (r.result == "refused") return fail(r.code);
        json j = r.data;
        j["ok"] = true;
        return j;
    };
    if (cmd == "folders.list") {
        json a = json::array();
        for (auto& r : env_.folders->list()) {   // the shell user sees full paths
            a.push_back({{"root_id", r.root_id}, {"path", r.path}, {"label", base_name(r.path)}, {"state", r.state},
                         {"tracks", r.tracks}, {"last_scan_ms", opt_ms(r.last_scan_ms)}, {"auto_added", r.auto_added}, {"locked", r.locked}});
            add_offline_reason(a.back(), r);
        }
        return json{{"ok", true}, {"folders", a}, {"max_folders", kMaxFolders}, {"locked", env_.folders->roots_locked()}};
    }
    if (cmd == "folders.add") {
        if (!req.contains("path") || !req["path"].is_string()) return fail("bad_request");
        std::string p = req["path"];
        if (p.size() > 4096 || !platform::is_absolute_path(p)) return fail("bad_request");
        if (env_.folders->roots_locked()) return fail("locked");
        int err = 0;
        auto rp = real_path(p, &err);
        if (!rp) return fail((err == EACCES || err == EPERM) ? "unreadable" : "not_found");
        fileops::FileStat st{};
        if (fileops::stat(rp->c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return fail("not_found");
        std::string root_id;
        bool started = false;
        std::string code = add_root(*rp, false, root_id, started);   // outside the bases is fine for the shell
        if (!code.empty()) return fail(code);
        return json{{"ok", true}, {"root_id", root_id}, {"path", *rp}, {"scan_started", started}};
    }
    if (cmd == "folders.remove") {
        if (!req.contains("root_id") || !req["root_id"].is_string() || !is_id26(req["root_id"].get<std::string>())) return fail("bad_request");
        return out(folders_remove(req));
    }
    if (cmd == "settings.get") {
        json args = json::object();
        if (req.contains("keys")) args["keys"] = req["keys"];
        if (!args_ok("admin.settings.get", args)) return fail("bad_request");
        return out(settings_get(args));
    }
    if (cmd == "settings.set") {
        json args = json::object();
        if (req.contains("values")) args["values"] = req["values"];
        if (!args_ok("admin.settings.set", args)) return fail("bad_request");
        return out(settings_set(nullptr, args));   // no self_lockout on the socket
    }
    if (cmd == "devices.rename") {
        json args = req;
        args.erase("cmd");
        if (!args_ok("admin.devices.rename", args)) return fail("bad_request");
        return out(devices_rename(args));
    }
    if (cmd == "devices.set_role") {
        std::string id = jstr(req, "device_id");
        auto role = role_from_name(jstr(req, "role"));
        if (id.empty() || id.size() > 40 || !role) return fail("bad_request");
        json d;
        // The shell user has host access: it may hand ownership to any device (ADMIN.md §8).
        std::string code = set_role("", Role::Owner, id, *role, d);
        if (!code.empty()) return fail(code);
        d["ok"] = true;
        return d;
    }
    return std::nullopt;
}

// ================================================================ server adapter
namespace {
class CoreServerOps : public ServerOps {
public:
    CoreServerOps(Core& c, std::function<json()> st) : core_(c), status_(std::move(st)) {}
    bool serving() override { return core_.server != nullptr; }
    int port() override { return core_.cfg.port; }
    std::vector<BoundAddress> bound_addresses() override {
        std::vector<BoundAddress> v;
        if (core_.server) for (auto& [ip, cls] : core_.server->bindings()) v.push_back({ip, cls});
        return v;
    }
    int active_streams() override { return core_.server ? core_.server->active_streams() : 0; }
    int active_transcodes() override { return core_.server ? core_.server->active_transcodes() : 0; }
    std::set<std::string> online_devices() override { return core_.server ? core_.server->online_devices() : std::set<std::string>(); }
    std::map<std::string, std::string> online_device_classes() override {
        return core_.server ? core_.server->online_device_classes() : std::map<std::string, std::string>();
    }
    int device_sockets(const std::string& id) override { return core_.server ? core_.server->device_sockets(id) : 0; }
    int close_device(const std::string& id) override { return core_.server ? core_.server->close_device(id) : 0; }
    std::string open_pairing(int ttl, Role role, std::string& code) override {
        return core_.server ? core_.server->open_pairing_window(ttl, role, code) : std::string("pairing_closed");
    }
    bool close_pairing() override { return core_.server && core_.server->close_pairing(); }
    void publish(const std::string& topic, const json& data) override {
        if (core_.server) core_.server->publish_event(topic, data);
    }
    void restrict_events(const std::string& id) override { if (core_.server) core_.server->restrict_events(id); }
    std::string issue_diag_ticket(const Caller& c, json& data) override {
        if (!core_.server) return "busy";
        return core_.server->issue_diag_ticket(c.device_id, c.sid, c.session_gen,
                                               [this] { return export_diag_bundle(core_, status_ ? status_() : json::object()); }, data);
    }
private:
    Core& core_;
    std::function<json()> status_;
};
} // namespace

std::unique_ptr<ServerOps> make_server_ops(Core& core, std::function<json()> diag_status) {
    return std::make_unique<CoreServerOps>(core, std::move(diag_status));
}

} // namespace fidenne
