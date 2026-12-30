// SPDX-License-Identifier: GPL-3.0-only
#include "roots.hpp"
#include "../common/log.hpp"
#include "../common/util.hpp"
#include "../platform/fspath.hpp"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdlib>
#ifdef __GLIBC__
#include <malloc.h>
#endif
#include "platform/files.hpp"
#ifndef _WIN32
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fidenne {

namespace {

// a is b, or a lies below b (component-wise), by the platform's path rules (C-08 fspath).
bool is_same_or_below(const std::string& a, const std::string& b) { return platform::path_same_or_below(a, b); }

// A persisted root as the index knows it: only the lexical clean-up (a trailing '/', "//" and "/./" go), never the
// resolved path. The realpath() result is used only where it equals that clean-up, which is the same string, so a
// spelling that resolves elsewhere (a folder swapped for a symlink while the Core was down, a symlinked or ".."
// spelling written by hand) is kept as written: the scanner pins it, the walk refuses it as moved (quietly, without
// a pass loop), and no symlink target ever becomes a root or reaches settings.json. RootsService::add() saves
// realpath()s, so an untouched settings.json is unchanged here. *elsewhere: the spelling resolves to another path.
std::string canonical_root_path(const std::string& p, bool* elsewhere = nullptr) {
    if (elsewhere) *elsewhere = false;
#ifdef _WIN32
    if (!platform::is_absolute_path(p)) return p;
    auto out = platform::pathstr_detail::win_plain(p);
    std::replace(out.begin(), out.end(), '\\', '/');
    while (out.size() > 3 && out.back() == '/') out.pop_back();
#else
    if (p.empty() || p[0] != '/' || p.find('\0') != std::string::npos) return p;
    std::string out;
    size_t i = 0;
    while (i < p.size()) {
        size_t j = p.find('/', i);
        if (j == std::string::npos) j = p.size();
        std::string c = p.substr(i, j - i);
        if (!c.empty() && c != ".") out += "/" + c;
        i = j + 1;
    }
    if (out.empty()) out = "/";
#endif
    char rp[PATH_MAX];
    if (elsewhere && fileops::realpath(out.c_str(), rp)) *elsewhere = out != rp;
    return out;
}

// Same list with every path cleaned up; a root written twice (two spellings) keeps its first entry. With `ids`, a
// root whose spelling resolves elsewhere is logged once (it stays offline as moved until the folder is back).
void canonicalise_roots(RootsState& st, const Ids* ids = nullptr) {
    std::vector<RootRecord> roots;
    for (auto& r : st.roots) {
        bool elsewhere = false;
        r.path = canonical_root_path(r.path, ids ? &elsewhere : nullptr);
        bool dup = false;
        for (const auto& k : roots) dup = dup || k.path == r.path;
        if (dup) continue;
        if (elsewhere) log::warn("root_spelling_resolves_elsewhere", {{"root", ids->root_id(r.path)}});
        roots.push_back(std::move(r));
    }
    st.roots = std::move(roots);
    for (auto& d : st.dismissed) d = canonical_root_path(d);
}

} // namespace

const char* root_result_name(RootResult r) {
    switch (r) {
        case RootResult::Ok: return "ok";
        case RootResult::Exists: return "exists";
        case RootResult::Overlaps: return "overlaps";
        case RootResult::Unreadable: return "unreadable";
        case RootResult::OutsideBase: return "outside_base";
        case RootResult::Limit: return "limit";
        case RootResult::Locked: return "locked";
        case RootResult::NotFound: return "not_found";
        case RootResult::WriteFailed: return "write_failed";
        case RootResult::Unsupported: return "unsupported";
    }
    return "";
}

bool storable_root_path(const std::string& p) {
    if (p.size() > 4096 || !platform::is_absolute_path(p) || !utf8_valid(p)) return false;   // drive / UNC paths on Windows
    for (unsigned char c : p) if (c < 0x20 || c == 0x7f) return false;
    return true;
}

RootsOptions RootsOptions::for_host(const std::string& host_type) {
    RootsOptions o;
    bool app = host_type == "app";
    o.discover = app ? desktop_discover_options() : default_discover_options();
    o.auto_add = !app;
    o.allowed_bases = o.discover.bases;
    o.allowed_bases.insert(o.allowed_bases.end(), o.discover.direct.begin(), o.discover.direct.end());
    return o;
}

RootsService::RootsService(Scanner& scanner, const Ids& ids, RootsStore& store, RootsOptions opts)
    : scanner_(scanner), ids_(ids), store_(store), opts_(std::move(opts)), locked_(store.roots_locked()) {
    if (!locked_) {
        state_ = store_.load_roots();
        canonicalise_roots(state_, &ids_);   // the same spelling initial_roots() gave the scanner (lexical only)
        // Pin every root at that spelling, not at what it resolves to now: a folder swapped for a symlink while the
        // Core was down (or later), or a symlinked spelling in settings.json, is refused by the walk as moved
        // instead of being followed, and stays written as it was.
        for (const std::string& r : scanner_.roots()) scanner_.pin_root_real_path(r);
    }
}

RootsService::~RootsService() { stop(); }

void RootsService::stop() {
    std::thread t;
    {
        std::lock_guard<std::mutex> g(mu_);
        cancel_ = true;
        t = std::move(th_);
    }
    if (t.joinable()) t.join();
}

std::vector<std::string> RootsService::initial_roots(const RootsStore& store) {
    if (store.roots_locked()) return store.env_roots();
    RootsState st = store.load_roots();
    canonicalise_roots(st);
    std::vector<std::string> out;
    for (const auto& r : st.roots) out.push_back(r.path);
    return out;
}

bool RootsService::locked() const { return locked_; }

std::vector<RootInfo> RootsService::list() {
    std::vector<RootInfo> out;
    RootsState st;
    {
        std::lock_guard<std::mutex> g(mu_);
        st = state_;
    }
    for (const RootStatus& r : scanner_.root_status()) {
        RootInfo i;
        i.root_id = r.root_id;
        i.path = r.path;
        i.locked = locked_;
        i.origin = "env";
        if (!locked_) {
            i.origin = "user";
            for (const auto& rec : st.roots) if (rec.path == r.path) i.origin = rec.origin;
        }
        i.state = r.scanning ? "scanning" : r.state;
        if (!r.scanning) i.reason = r.reason;
        i.tracks = r.tracks;
        i.last_scan_ms = r.last_scan_ms;
        out.push_back(std::move(i));
    }
    return out;
}

bool RootsService::under_allowed(const std::string& canonical) const {
    for (const std::string& b : opts_.allowed_bases) {
        char rp[PATH_MAX];
        // As with browse, a replaced detection base cannot authorize its new target.
        if (fileops::realpath(b.c_str(), rp) && b == rp && is_same_or_below(canonical, b)) return true;
    }
    return false;
}

bool RootsService::is_walked_base(const std::string& canonical) const {
    for (const std::string& b : opts_.discover.bases) {
        char rp[PATH_MAX];
        if (!fileops::realpath(b.c_str(), rp)) continue;
        if (is_same_or_below(canonical, rp) && is_same_or_below(rp, canonical)) return true;
    }
    return false;
}

RootResult RootsService::add(const std::string& path, bool enforce_base, std::string* root_id) {
    return add_impl(path, "user", enforce_base, root_id);
}

RootResult RootsService::add_impl(const std::string& path, const char* origin, bool enforce_base, std::string* root_id) {
    if (locked_) return RootResult::Locked;
    if (path.size() > 4096 || !platform::is_absolute_path(path)) return RootResult::NotFound;
    char rp[PATH_MAX];
    if (!fileops::realpath(path.c_str(), rp)) return errno == EACCES || errno == EPERM ? RootResult::Unreadable : RootResult::NotFound;
    std::string canon(rp);
    fileops::FileStat s{};
    if (fileops::stat(canon.c_str(), &s) != 0 || !S_ISDIR(s.st_mode)) return RootResult::NotFound;
    // The symlink escape check: judged on the resolved path, not on the one the caller typed.
    if (enforce_base && !opts_.allowed_bases.empty() && !under_allowed(canon)) return RootResult::OutsideBase;
    if (enforce_base && is_walked_base(canon)) return RootResult::OutsideBase;   // the base itself: only folders below it
    if (!storable_root_path(canon)) return RootResult::Unsupported;   // settings.json could not hold it
    if (DIR* d = ::opendir(canon.c_str())) ::closedir(d);
    else return RootResult::Unreadable;

    std::lock_guard<std::mutex> g(mu_);
    std::vector<std::string> cur = scanner_.roots();
    for (const std::string& r : cur) {
        if (r == canon) return RootResult::Exists;
        if (is_same_or_below(canon, r) || is_same_or_below(r, canon)) return RootResult::Overlaps;
    }
    if (int(cur.size()) >= kMaxRoots) return RootResult::Limit;
    RootsState next = state_;
    next.configured = true;
    next.roots.erase(std::remove_if(next.roots.begin(), next.roots.end(), [&](const RootRecord& r) { return r.path == canon; }), next.roots.end());   // while remove() is at work
    next.roots.push_back({canon, origin});
    next.dismissed.erase(std::remove(next.dismissed.begin(), next.dismissed.end(), canon), next.dismissed.end());
    if (!store_.save_roots(next)) return RootResult::WriteFailed;   // nothing changed
    if (!scanner_.add_root(canon, std::string(origin) == "auto" ? ScanTrigger::Automatic : ScanTrigger::Manual)) {
        store_.save_roots(state_);
        return RootResult::WriteFailed;
    }
    state_ = std::move(next);
    if (root_id) *root_id = ids_.root_id(canon);
    return RootResult::Ok;
}

RootResult RootsService::remove(const std::string& root_id, int64_t* removed_tracks) {
    if (removed_tracks) *removed_tracks = 0;
    if (locked_) return RootResult::Locked;
    std::string path;
    for (const std::string& r : scanner_.roots()) if (ids_.root_id(r) == root_id) { path = r; break; }
    if (path.empty()) return RootResult::NotFound;
    {   // Can settings.json be written at all? Asked before anything is changed.
        std::lock_guard<std::mutex> g(mu_);
        if (!store_.save_roots(state_)) return RootResult::WriteFailed;
    }
    // The library first: a folder that is still in settings.json is scanned again and comes back whole, after a stop in
    // between too. The other way round its songs would stay, and no scan would ever look at them.
    int64_t n = scanner_.remove_root(path);   // waits for this root's walk to stop; outside mu_
    if (n == -2) return RootResult::WriteFailed;
    {
        std::lock_guard<std::mutex> g(mu_);
        if (scanner_.has_root(path)) return RootResult::Ok;   // added again meanwhile
        RootsState next = state_;
        next.configured = true;
        std::string origin = "user";
        for (auto it = next.roots.begin(); it != next.roots.end(); ++it)
            if (it->path == path) { origin = it->origin; next.roots.erase(it); break; }
        if (origin == "auto" && std::find(next.dismissed.begin(), next.dismissed.end(), path) == next.dismissed.end()) {
            next.dismissed.push_back(path);
            while (int(next.dismissed.size()) > kMaxDismissed) next.dismissed.erase(next.dismissed.begin());
        }
        if (!store_.save_roots(next)) { scanner_.add_root(path, ScanTrigger::Automatic); return RootResult::WriteFailed; }
        state_ = std::move(next);
    }
    if (removed_tracks) *removed_tracks = n < 0 ? 0 : n;
    return RootResult::Ok;
}

// ---------------- detection ----------------
std::string RootsService::candidate_state_locked(const std::string& path) const {
    if (std::find(state_.dismissed.begin(), state_.dismissed.end(), path) != state_.dismissed.end()) return "dismissed";
    for (const std::string& r : scanner_.roots()) {
        if (r == path) return "added";
        if (is_same_or_below(path, r) || is_same_or_below(r, path)) return "overlaps";
    }
    return "suggested";
}

bool RootsService::start_detection() {
    std::lock_guard<std::mutex> g(mu_);
    if (disc_.detecting || cancel_ || discover_abandoned_walkers() > 0) return false;
    if (th_.joinable()) th_.join();   // the previous pass has ended
    disc_.detecting = true;
    th_ = std::thread([this] { run_detection(); });
    return true;
}

void RootsService::run_detection() {
    DiscoverResult res = discover_music_folders(opts_.discover, &cancel_);
    int64_t strong = 0;
    for (const auto& c : res.candidates) strong += c.strong;
    log::info("detect_done", {{"candidates", int64_t(res.candidates.size())}, {"strong", strong}, {"unreadable", int64_t(res.unreadable.size())},
                              {"dirs", res.dirs_visited}, {"ms", res.elapsed_ms}, {"truncated_by", log::word(res.truncated_by)}});
    if (cancel_) { std::lock_guard<std::mutex> g(mu_); disc_.detecting = false; return; }

    std::vector<std::string> added;
    // First run only: exactly one strong, readable, not-dismissed candidate is added without asking.
    std::string pick;
    {
        std::lock_guard<std::mutex> g(mu_);
        if (opts_.auto_add && !locked_ && !state_.configured) {
            int n = 0;
            for (const auto& c : res.candidates)
                if (c.strong && c.readable && candidate_state_locked(c.path) == "suggested") { ++n; pick = c.path; }
            if (n != 1) pick.clear();
        }
    }
    if (!pick.empty()) {
        std::string id;
        if (add_impl(pick, "auto", true, &id) == RootResult::Ok) added.push_back(id);   // same base check as a person's add
    }
    std::lock_guard<std::mutex> g(mu_);
    DiscoveryStatus d;
    d.detected_ms = now_unix_ms();
    d.unreadable = res.unreadable;
    d.dirs_visited = res.dirs_visited;
    d.elapsed_ms = res.elapsed_ms;
    d.truncated = res.truncated;
    d.truncated_by = res.truncated_by;
    d.auto_added = added;
    for (const auto& c : res.candidates) {
        RootCandidate r;
        r.id = ids_.root_id(c.path);
        r.path = c.path;
        r.label = c.label;
        r.est_tracks = c.audio_sampled;
        r.sample_complete = c.sample_complete;
        r.readable = c.readable;
        r.strong = c.strong;
        r.state = candidate_state_locked(c.path);
        d.candidates.push_back(std::move(r));
    }
    d.detecting = false;
    disc_ = std::move(d);
#ifdef __GLIBC__
    ::malloc_trim(0);   // give the pass's buffers back: a wide pass can touch tens of MiB, the idle budget is 40
#endif
}

DiscoveryStatus RootsService::discovery() const {
    std::lock_guard<std::mutex> g(mu_);
    DiscoveryStatus d = disc_;
    // States can change after the pass (add/remove): report them as they are now.
    for (auto& c : d.candidates) c.state = candidate_state_locked(c.path);
    return d;
}

} // namespace fidenne
