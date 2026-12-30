// SPDX-License-Identifier: GPL-3.0-only
#include "roots_adapter.hpp"
#include "library/roots.hpp"
#include "library/scanner.hpp"
#include "platform/fspath.hpp"

#include <algorithm>
#include <climits>
#include <cstdlib>
#include "platform/files.hpp"

namespace fidenne {

RootsAdapter::RootsAdapter(RootsService& roots, Scanner& scanner, std::string host_type)
    : roots_(roots), scanner_(scanner), host_type_(std::move(host_type)) {}

std::string RootsAdapter::contract_state(const std::string& s) {
    if (s == "online" || s == "offline" || s == "unreadable" || s == "scanning") return s;
    if (s == "pending") return "scanning";   // queued for its first scan (older C-02 word)
    return "offline";
}

std::vector<FolderRoot> RootsAdapter::list() {
    std::vector<FolderRoot> out;
    for (const RootInfo& r : roots_.list()) {
        FolderRoot f;
        f.root_id = r.root_id;
        f.path = r.path;
        f.state = contract_state(r.state);
        f.reason = r.reason;
        f.tracks = r.tracks;
        if (r.last_scan_ms > 0) f.last_scan_ms = r.last_scan_ms;
        f.auto_added = r.origin == "auto";
        f.locked = r.locked;
        out.push_back(std::move(f));
    }
    return out;
}

bool RootsAdapter::roots_locked() { return roots_.locked(); }

std::vector<std::string> RootsAdapter::detection_bases() {
    std::vector<std::string> out;
    for (const std::string& b : roots_.allowed_bases()) {
        char rp[PATH_MAX];
        if (b != "/" && fileops::realpath(b.c_str(), rp) && b == rp) out.push_back(b);
    }
    return out;
}

std::vector<std::string> RootsAdapter::root_bases() {
    std::vector<std::string> out;
    if (host_type_ != "app" || roots_.locked()) return out;
    // Desktop-app host: the folders the user added locally count as bases too (coordinator decision).
    // A root below a music folder is reached from there already and is not listed twice.
    const auto bases = detection_bases();
    for (const RootInfo& r : roots_.list()) {
        if (r.origin == "env" || r.path == "/") continue;
        // Only a plain folder: a root whose path now holds a link (swapped live, or while the Core was
        // down) would move the base to the link's target (review M1). The string is handed on as checked.
        char rp[PATH_MAX];
        if (!fileops::realpath(r.path.c_str(), rp) || r.path != rp) continue;
        bool covered = false;
        for (const std::string& x : bases) covered = covered || platform::path_same_or_below(r.path, x);
        if (!covered && std::find(out.begin(), out.end(), r.path) == out.end()) out.push_back(r.path);
    }
    return out;
}

std::vector<std::string> RootsAdapter::walked_bases() { return roots_.walked_bases(); }

CandidateList RootsAdapter::candidates(bool refresh) {
    CandidateList cl;
    if (refresh && !roots_.locked()) roots_.start_detection();   // false while a pass runs: the running one answers
    DiscoveryStatus d = roots_.discovery();
    cl.detecting = d.detecting;
    if (d.detected_ms > 0) cl.detected_ms = d.detected_ms;
    for (const RootCandidate& c : d.candidates) {
        if (c.state != "suggested") continue;   // added / overlapping / dismissed ones are not offered again
        FolderCandidate f;
        f.path = c.path;
        f.est_tracks = c.est_tracks;
        f.readable = c.readable;
        cl.items.push_back(std::move(f));
    }
    return cl;
}

std::string RootsAdapter::add(const std::string& realpath, bool confine, std::string& root_id, bool& scan_started) {
    scan_started = false;
    RootResult r = roots_.add(realpath, confine, &root_id);
    switch (r) {
        case RootResult::Ok: scan_started = true; return "";   // the scanner takes a new root at once
        case RootResult::WriteFailed: return "busy";             // settings.json not written: nothing changed
        default: return root_result_name(r);
    }
}

std::string RootsAdapter::remove(const std::string& root_id, int64_t& removed_tracks) {
    removed_tracks = 0;
    RootResult r = roots_.remove(root_id, &removed_tracks);
    switch (r) {
        case RootResult::Ok: return "";
        case RootResult::WriteFailed: return "busy";
        case RootResult::Locked: return "locked";
        default: return "not_found";
    }
}

std::string RootsAdapter::rescan(const std::string&, bool, bool& started) {
    // One pass walks every root (incremental: unchanged files are not re-read). A per-root or full
    // re-read pass needs a scanner mode it does not have yet; the contract allows either.
    started = scanner_.request_scan();
    return "";
}

bool RootsAdapter::scanning() { return scanner_.scanning(); }

bool RootsAdapter::set_rescan_interval_min(int minutes) {
    scanner_.set_rescan_interval_min(minutes);
    return true;
}

} // namespace fidenne
