// SPDX-License-Identifier: GPL-3.0-only
// C-02: music folder auto-detection (PLAN §2a step 2, ADMIN.md "감지 기준 폴더").
//
// Read-only and bounded: a breadth-first walk of the detection bases to depth 3,
// at most 2,000 directories opened and 10 s per pass (all three are options).
// It never follows symbolic links, never writes, skips NAS system folders
// (@eaDir, #recycle, .snapshot, ...) and reports directories it cannot read.
// Directory names are never logged by this module.
#pragma once
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace fidenne {

// True for folders a NAS or OS creates for itself: they hold thumbnails, deleted
// files and snapshots, never the user's library: hidden dot-folders and the exact
// names @eaDir, #recycle, #snapshot, @Recycle, @Recently-Snapshot, $RECYCLE.BIN,
// System Volume Information, ... (case-insensitive). Used by the scanner inside a
// root, so it holds only names that cannot be an album: "Recycled", "Recycler",
// "Temporary Items" and the like are ordinary folders there and are indexed.
bool is_nas_system_dir(const std::string& name);

// is_nas_system_dir() plus names that are only skipped while looking for music folders
// (lost+found, Network Trash Folder, Temporary Items, Backups.backupdb). Never used inside a root.
bool is_discovery_skip_dir(const std::string& name);

// 0 = not a music-like name, 1 = contains a music word ("My Music"), 2 = is one ("music", "음악").
int music_name_match(const std::string& name);

struct DiscoverOptions {
    std::vector<std::string> bases;    // walked: their sub folders are candidates
    std::vector<std::string> direct;   // each is itself a candidate when it exists (~/Music, /music)
    int max_depth = 3;                 // candidate folders are at most this deep below a base
    int max_dirs = 2000;               // directories opened in one pass
    int max_ms = 10000;                // wall clock for one pass
    int evidence_extra_depth = 2;      // how far below a candidate audio files are counted
    int max_nodes = 20000;             // folders remembered in one pass (memory bound, a few MiB)
};

struct DiscoverCandidate {
    std::string path;                  // absolute, no symlink followed to reach it
    std::string label;                 // last path component
    int score = 0;                     // name (exact 6, word 3) + audio (any 4, mostly audio 2)
    bool strong = false;               // score >= 6: safe to add without asking
    int64_t audio_sampled = 0;         // audio files seen in the sample: a lower bound of the track count
    bool sample_complete = false;      // the whole folder was sampled (the count is exact)
    bool readable = true;
};

struct UnreadableDir {
    std::string path;
    std::string reason;                // permission_denied | io_error
};

struct DiscoverResult {
    std::vector<DiscoverCandidate> candidates;   // best first
    std::vector<UnreadableDir> unreadable;       // at most 64
    int64_t dirs_visited = 0;
    int64_t nodes = 0;                           // folders remembered (<= max_nodes)
    int64_t elapsed_ms = 0;
    bool truncated = false;                      // a bound stopped the pass early
    std::string truncated_by;                    // "" | "dirs" | "time" | "cancelled" | "stuck" (an earlier pass is still blocked on a dead mount: nothing was walked)
};

// Headless host. Container: /nas walked, /music direct (keeps a plain `-v dir:/music` setup
// working). Otherwise /srv /mnt /media /share /volume* walked and /home/*/Music, ~/Music,
// /music direct. FIDENNE_TEST_HOOKS builds read FIDENNE_TEST_DETECT_BASES (":"-separated,
// walked) instead, on both functions.
DiscoverOptions default_discover_options();

// Desktop-app host: the user's own music locations only: ~/Music, the localized XDG music
// folder (user-dirs.dirs XDG_MUSIC_DIR, e.g. ~/음악) as direct candidates; /Volumes (external
// disks, NAS mounts) walked on macOS.
DiscoverOptions desktop_discover_options();

// Walkers abandoned by a pass that hit its time limit or was cancelled and that are still
// blocked in a directory read (dead mount). While there is one, discover_music_folders()
// walks nothing ("stuck"): a retry loop cannot pile up threads and descriptors.
int discover_abandoned_walkers();

// Runs one bounded pass. `cancel` (optional) stops it early. Returns within
// max_ms plus a short grace even when a directory read hangs on a dead mount
// (the stuck read is abandoned on a detached thread).
DiscoverResult discover_music_folders(const DiscoverOptions& opts, const std::atomic<bool>* cancel = nullptr);

} // namespace fidenne
