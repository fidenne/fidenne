// SPDX-License-Identifier: GPL-3.0-only
// C-02: library roots that can change while the Core runs, plus auto-detection.
//
// This is the narrow API the admin words folders.list / .candidates / .add /
// .remove (C-03) and the `scan` events (C-04, via Scanner::progress()) sit on:
//
//   RootsService svc(scanner, ids, settings /*RootsStore*/, RootsOptions::for_host(host_type));
//   svc.list()                      -> folders.list      (RootInfo: root_id, state, tracks, origin, locked)
//   svc.discovery()                 -> folders.candidates (detecting, detected_ms, candidates)
//   svc.start_detection()           -> candidates refresh (false while a pass runs; C-03 rate-limits 30 s)
//   svc.add(path, enforce_base)     -> folders.add       (RootResult -> exists / overlaps / unreadable / ...)
//   svc.remove(root_id, &removed)   -> folders.remove    (not_found / locked)
//
// Rules:
//  * FIDENNE_MUSIC_ROOTS set  -> the roots are exactly those, folder management is `locked`
//    (add/remove return Locked, no auto-detection), settings.json is not touched.
//  * Otherwise roots live in settings.json (`music_roots`, atomic write, written *before*
//    the scanner sees a change). A new root is scanned at once; a removed root's tracks
//    leave the index at once (files are never touched).
//  * First run (no `music_roots` key yet): one pass looks for music folders; exactly one
//    strong, readable candidate is added with origin "auto". Others stay suggestions.
//    An auto root the user removes is remembered (`music_roots_dismissed`) and never re-added.
//  * add() resolves symlinks first, so a link that leads outside the detection bases is
//    refused (OutsideBase) when `enforce_base` is true. The CLI passes false (shell = admin).
//  * Core never writes into a root: this module only reads directories.
// Paths and names are never logged, only root_id values.
#pragma once
#include "discover.hpp"
#include "root_store.hpp"
#include "scanner.hpp"

#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fidenne {

// Names match PROTOCOL.md 1.1 refusal codes where one exists.
// Unsupported: the folder's path is not storable_root_path() (not UTF-8, or with a control character).
enum class RootResult { Ok, Exists, Overlaps, Unreadable, OutsideBase, Limit, Locked, NotFound, WriteFailed, Unsupported };
const char* root_result_name(RootResult r);   // "ok" "exists" "overlaps" "unreadable" "outside_base" "limit" "locked" "not_found" "write_failed" "unsupported"

struct RootInfo {
    std::string root_id;       // id26 (Ids::root_id of the path)
    std::string path;          // never leaves the host except over the local admin socket
    std::string origin;        // "env" | "user" | "auto"
    std::string state;         // the contract words: online | offline | unreadable (the root itself cannot be read) | scanning (also: queued for its first scan)
    int64_t tracks = 0;
    int64_t last_scan_ms = 0;
    bool locked = false;       // decided by FIDENNE_MUSIC_ROOTS
    std::string reason;
};

struct RootCandidate {
    std::string id;            // Ids::root_id(path): stable, usable as cand_id
    std::string path;
    std::string label;
    int64_t est_tracks = 0;    // audio files sampled: a lower bound unless sample_complete
    bool sample_complete = false;
    bool readable = true;
    bool strong = false;
    std::string state;         // suggested | added | overlaps | dismissed
};

struct DiscoveryStatus {
    bool detecting = false;
    int64_t detected_ms = 0;                   // unix ms the last pass ended, 0 = none yet
    std::vector<RootCandidate> candidates;
    std::vector<UnreadableDir> unreadable;     // "found but cannot read" (permission fix hint in the app)
    int64_t dirs_visited = 0;
    int64_t elapsed_ms = 0;
    bool truncated = false;
    std::string truncated_by;
    std::vector<std::string> auto_added;       // root_ids added by the last pass
};

struct RootsOptions {
    DiscoverOptions discover;                  // auto-detection bounds and bases
    std::vector<std::string> allowed_bases;    // add(..., enforce_base=true) must resolve to or below one; empty = anywhere
    bool auto_add = true;                      // false: suggestions only (desktop app host)
    // Network callers (add with enforce_base=true, and the browse words) are confined to the bases on every host:
    //  headless: default_discover_options() (container /nas; else /srv /mnt /media /share /volume* /home/*/Music ~/Music), auto-add on;
    //  "app" (desktop host): desktop_discover_options() = the user's music folders (~/Music, the localized XDG music dir,
    //  /Volumes on macOS), nothing auto-added. Local callers (CLI / local pipe) pass enforce_base=false.
    static RootsOptions for_host(const std::string& host_type);
};

class RootsService {
public:
    RootsService(Scanner& scanner, const Ids& ids, RootsStore& store, RootsOptions opts);
    ~RootsService();
    RootsService(const RootsService&) = delete;
    RootsService& operator=(const RootsService&) = delete;

    // Roots to construct the Scanner with: the env roots when locked, else settings.json's.
    static std::vector<std::string> initial_roots(const RootsStore& store);

    bool locked() const;
    // The bases add(enforce_base=true) is confined to: use the same list to confine browse.
    const std::vector<std::string>& allowed_bases() const { return opts_.allowed_bases; }
    // The walked detection bases (/nas, /srv, /Volumes, ...): with enforce_base=true a base folder itself
    // is refused (OutsideBase): only folders below it can become roots (owner decision for 0.2).
    const std::vector<std::string>& walked_bases() const { return opts_.discover.bases; }
    bool is_walked_base(const std::string& canonical) const;
    std::vector<RootInfo> list();
    RootResult add(const std::string& path, bool enforce_base = true, std::string* root_id = nullptr);
    RootResult remove(const std::string& root_id, int64_t* removed_tracks = nullptr);

    // Runs one detection pass on a background thread; first run also auto-adds. false = already running,
    // or an earlier pass is still blocked on a dead mount (see discover_abandoned_walkers()).
    bool start_detection();
    DiscoveryStatus discovery() const;
    void stop();   // cancels a running pass and joins it

private:
    RootResult add_impl(const std::string& path, const char* origin, bool enforce_base, std::string* root_id);
    bool under_allowed(const std::string& canonical) const;
    void run_detection();
    std::string candidate_state_locked(const std::string& path) const;

    Scanner& scanner_;
    const Ids& ids_;
    RootsStore& store_;
    RootsOptions opts_;
    const bool locked_;
    mutable std::mutex mu_;
    RootsState state_;
    DiscoveryStatus disc_;
    std::atomic<bool> cancel_{false};
    std::thread th_;
};

} // namespace fidenne
