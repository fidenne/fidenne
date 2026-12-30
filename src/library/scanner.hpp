// SPDX-License-Identifier: GPL-3.0-only
// Incremental, read-only library scanner (FR-LIB-01/05/06) driving the
// isolated scan worker (FR-REL-02).
#pragma once
#include "artwork.hpp"
#include "db.hpp"
#include "json.hpp"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <sys/types.h>
#include "platform/proc.hpp"
#include <thread>
#include <utility>
#include <vector>

namespace fidenne {

using json = nlohmann::json;

// Stable opaque ids derived from the core secret kept in auth.db, so they
// survive a library.db rebuild (FR-LIB-04, FR-LIB-09). A new file's id comes from its first path; after that
// the id belongs to the recording and follows it (Scanner, "ids follow the recording").
class Ids {
public:
    explicit Ids(std::vector<uint8_t> secret) : secret_(std::move(secret)) {}
    std::string root_id(const std::string& canonical_path) const;
    std::string track_id(const std::string& root_id, const std::string& rel_path_raw, int salt = 0) const;
    std::string artist_id(const std::string& artist) const;
    std::string album_id(const std::string& album_artist, const std::string& album) const;
private:
    std::string mac26(const std::string& msg) const;
    std::vector<uint8_t> secret_;
};

class WorkerClient {
public:
    explicit WorkerClient(std::string exe, int timeout_ms = 20000) : exe_(std::move(exe)), timeout_ms_(timeout_ms) {}
    ~WorkerClient();
    // Any thread. Cancels the current read and every later one, without waiting for mu_.
    void cancel();
    // outcome: ok | crashed | timeout | protocol | spawn_failed | cancelled
    std::optional<json> probe(const std::string& abs_path, std::string& outcome);
    // Fingerprint or "-" if none. *read = false on read failure. Optional metadata includes the tags, without folder pictures.
    std::string fingerprint(const std::string& abs_path, bool* read = nullptr, json* metadata = nullptr);
#ifdef _WIN32
    int64_t pid() const { return pid_; }
#else
    pid_t pid() const { return pid_; }
#endif
    int restarts() const { return restarts_; }
private:
    std::optional<json> request(const std::string& payload, std::string& outcome);
    bool spawn();
    void kill_worker();
    std::string exe_;
    int timeout_ms_;
    std::mutex mu_;
    std::mutex child_mu_;   // after mu_ when both are needed; cancel() only takes this one
    std::atomic<bool> cancelled_{false};
#ifdef _WIN32
    std::atomic<int64_t> pid_{-1};
    std::unique_ptr<platform::Process> child_;
#else
    std::atomic<pid_t> pid_{-1};
    int in_ = -1, out_ = -1;
#endif
    std::atomic<int> restarts_{0};
};

struct ScanStats {
    int64_t seen = 0, probed = 0, unchanged = 0, added = 0, updated = 0, removed = 0, corrupt = 0, moved = 0;
};

// Live state of the running (or last) scan pass. Read-only for other modules
// (C-04 turns it into `scan` events): progress() returns a consistent-enough
// snapshot without blocking the scan. Counters run over the whole pass (all
// roots) and reset when a pass starts; the root_* fields describe the root being
// walked right now.
struct ScanProgress {
    bool scanning = false;
    bool paused = false;
    std::string phase = "idle";        // idle | walk | index   (walk = list + parse files, index = final DB step)
    std::string root_id;               // root being scanned, "" when idle
    int roots_total = 0, roots_done = 0;
    int64_t files_seen = 0;            // audio files found
    int64_t files_done = 0;            // of those: unchanged or probed
    int64_t errors = 0;                // files that could not be parsed
    int64_t dirs_unreadable = 0;       // folders the walk could not read, mostly no permission (skipped; the rest is indexed)
    int64_t root_files_seen = 0;       // same, current root only
    int64_t root_files_expected = 0;   // tracks the index held for this root at the start (0 = unknown, first scan)
    int64_t started_ms = 0;            // unix ms, 0 = never
    int64_t updated_ms = 0;            // unix ms of the last counter change
    int64_t finished_ms = 0;           // unix ms the last pass ended, 0 = never
    int64_t passes_finished = 0;       // passes completed since start (a counter, unlike the clock it never repeats)
};

// One configured root with what the index knows about it (admin folders.list).
struct RootStatus {
    std::string root_id, path;
    std::string state;                 // online | offline | unreadable | scanning (also: queued, never scanned yet)
    int64_t tracks = 0;                // indexed tracks that are not offline
    int64_t last_scan_ms = 0;
    bool scanning = false;             // this root is being walked now
    std::string reason;
};

enum class ScanTrigger { Manual, Automatic };

class Scanner {
public:
    Scanner(Db& db, std::mutex& db_mu, const Ids& ids, WorkerClient& worker, ArtCache& art,
            std::vector<std::string> roots, int probe_timeout_sec = 5);
    ~Scanner();
    // rescan_interval_min: periodic incremental rescan, 0 = off (PROTOCOL.md §5.3 settings).
    void start(bool full_first, int rescan_interval_min, int root_probe_sec);
    // A pass that ended by an error (the library could not be read or written, a folder could not be read for another
    // reason than permission) is made again after `first`, then after four times as long each time, at most every `most`:
    // 1, 4, 16, 64, 256 minutes, then every 17 hours, so that a disk that sleeps or has a fault is left alone. Also when
    // the periodic pass is off. Set before start().
    void set_retry_ms(int64_t first, int64_t most) { retry_first_ms_ = first; retry_most_ms_ = most; }
    void request_stop();   // cancel reads before draining sessions that may be waiting for artwork
    void stop();           // request_stop and join
    // Retimes the periodic rescan while running (admin.settings rescan_interval_min): the next periodic
    // pass is `minutes` from now; 0 turns it off. No restart needed.
    void set_rescan_interval_min(int minutes);
    int rescan_interval_min() const { return rescan_min_; }
    // Next periodic rescan deadline in monotonic ms (INT64_MAX when off); diagnostic.
    int64_t next_rescan_ms() const { return next_rescan_ms_.load(); }

    // Returns false when a scan is already running (request is ignored).
    bool request_scan(ScanTrigger trigger = ScanTrigger::Manual);
    bool scanning() const { return scanning_; }
    void set_paused(bool p);
    bool paused() const { return paused_; }
    json status_json();
    // Live progress of the scan pass (see ScanProgress). Thread-safe.
    ScanProgress progress() const;

    // ---- dynamic roots (C-02; used through RootsService in roots.hpp) ----
    // Paths are the strings the index ids are derived from: pass canonical paths.
    std::vector<std::string> roots() const;
    bool has_root(const std::string& path) const;
    std::vector<RootStatus> root_status();
    // Adds a root and starts a scan for it, also when a pass is running (the next pass
    // takes it). false = already present. No restart needed.
    bool add_root(const std::string& path, ScanTrigger trigger = ScanTrigger::Manual);
    // Declares `path` (already a canonical path, e.g. one saved by RootsService) to be the real path of
    // that root. A walk refuses the root, and marks it offline, when it no longer resolves to it
    // (the folder was swapped for a symlink or moved). Roots not pinned record their real path the
    // first time they are walked.
    void pin_root_real_path(const std::string& path);
    // Stops scanning the root, then takes its tracks out of the library and deletes its root row
    // (never touches files). The tracks stay as `missing`, so their ids and playlist entries come back
    // with the folder. Returns the removed track count, -1 when the root is unknown, -2 when the library could not be
    // written: then nothing was changed and the root stays.
    int64_t remove_root(const std::string& path);
    // Synchronous single pass (used by tests and by the thread).
    void scan_all();
    // Re-create missing thumbnails for an artwork hash on demand.
    bool regenerate_artwork(const std::string& hash);
    int64_t change_seq() const { return seq_; }
    // Probe threads still blocked on a root (a hung NFS/SMB mount). At most two per root: the folder itself, and the place
    // in it that met a read error (place_answers).
    int blocked_probes();

private:
    struct ProbeState;
    enum class RootState { Online, Offline };
    RootState probe_root(const std::string& path, int* entries_out = nullptr, int* err_out = nullptr);
    // The work of a probe on a thread of its own, so that a mount that hangs does not hang the scanner. One per key.
    RootState timed_probe(const std::string& key, std::function<void(bool& ok, int& err, int& entries)> work, int* entries_out, int* err_out);
    // Can the place that ended the last walk of this root by a read error be read now? Also yes when it is gone.
    bool place_answers(const std::string& root, const std::string& path);
    void scan_root(const std::string& configured);
    // True when `configured` still resolves, but no longer to the real path it was pinned to / first walked as
    // (a swapped symlink or a moved folder). Cheap: one realpath, the root's own record; no walk, no DB.
    bool root_moved(const std::string& configured);
    // reason "unreadable" stores the root status `unreadable` (permission); every other reason stores `offline`.
    void mark_root_offline(const std::string& root_id, const std::string& canonical, const char* reason);
    // Scan writes are queued and applied in short transactions under mu_, so no
    // transaction stays open on the shared connection while the scanner waits
    // on the worker (other users of the connection keep working during a scan).
    void enqueue(std::function<void()> write);
    void flush_pending();
    // ---- ids follow the recording (core-playlist-keep) ----
    // A file that a complete walk did not find keeps its row as `missing`. A file at a place without a row, or whose
    // content is another one than its row says, takes over the row of the same recording (fingerprint of the audio) if
    // that recording is no longer at its old place. Whether it is may only be known when the walk is over: such a file
    // is held and settled then. A root that is away says nothing: its rows are neither missing nor given to a copy.
    struct Row {
        std::string track_id, root_id, rel, status, title, artist, album, codec, fp;
        bool listed = false;   // in a playlist
        int64_t size = 0, mtime_ns = 0, gen = 0, audio_offset = 0, audio_bytes = 0, duration_ms = 0;
    };
    // Scan thread only. Folders (root_id) that did not answer in the last passes, for whatever reason: a disk that wakes up
    // slowly cannot be told from one that was unplugged. A file that may be one of their songs has no row for the first
    // two of these passes (about five minutes); then it gets an id of its own, so that a drive that is away for long does
    // not hide a copy for ever.
    struct Away { int passes = 0; int64_t counted_ms = 0; };
    std::map<std::string, Away> away_;
    static constexpr int kAwayPasses = 2;
    void note_away(const std::string& root_id);
    bool may_return(const Row& c);   // c lies in such a folder. Takes roots_mu_: not with mu_ held.
    struct Held { std::string root, canonical, root_id, rel, fp; int64_t gen = 0; bool done = false; std::string title, artist; };
    enum class Place { InPlace, New, Take, Hold, RootMoved };
    Place place_of(const Held& f, int64_t size, int64_t mtime_ns, const json& r, const std::function<bool()>& same_root,
                   std::string& take_id, bool& other_root);
    void settle(std::vector<Held>& files, ScanStats& st, bool other_roots);
    bool settle_one(const Held& f, bool only_take, ScanStats& st);
    bool vanished(const Row& c);   // its root is there, the file is not
    bool at_home(const Row& c, const Held& f, const std::map<std::string, std::string>& root_paths);   // missing, but its file is back
    std::set<std::string> root_ids();
    // These expect mu_ held.
    std::optional<Row> row_at(const std::string& root_id, const std::string& rel);
    std::vector<Row> same_recording(const std::string& root_id, const std::string& rel, int64_t size, int64_t mtime_ns, const json& r, bool& crowd);
    static bool weak_match(const Row& at, int64_t size, int64_t mtime_ns, const json& r);
    // The file at the place of row `at` is another recording: is it the same song (a better copy)?
    static bool same_song(const Row& at, const std::string& fp, const std::string& rel, const std::string& title, const std::string& artist);
    bool leave_place(const Held& f);   // f gets no row yet: a row at its place that is another song must not stand for it
    void take_over(const std::string& track_id, const Held& f, int64_t size, int64_t mtime_ns, const json& r, ScanStats& st);
    void displace(const Row& at);
    bool insert_row(const std::string& root_id, const std::string& rel, int64_t size, int64_t mtime_ns);
    int64_t mark_missing(const std::string& root_id, int64_t gen, std::set<std::string>* gone = nullptr);
    // The two helpers below expect mu_ held and run inside flush_pending() or settle_one().
    void apply_probe(const std::string& root_id, const std::string& rel, int64_t size, int64_t mtime_ns,
                     int64_t gen, const json& r, bool existed, ScanStats& st);
    // The file is there, but it could not be read this time. Never a verdict about the song: a row with tags stays as it is
    // and is read again in the next pass. Only a file that brought the worker down (`file`) in three passes in a row is
    // stored as damaged. Expects mu_ held.
    void not_read(const std::string& root_id, const std::string& rel, int64_t size, int64_t mtime_ns, int64_t gen, bool file);
    void mark_corrupt(const std::string& root_id, const std::string& rel, int64_t size, int64_t mtime_ns, int64_t gen, bool existed);
    void store_art(const json& r);
    void loop(int root_probe_sec);
    int64_t next_seq() { return ++seq_; }
    void set_progress_phase(const char* phase, const std::string& root_id);

    Db& db_;
    std::mutex& mu_;
    std::map<std::string, std::string> offline_reason_;  // root_id, guarded by mu_; rediscovered after restart
    const Ids& ids_;
    WorkerClient& worker_;
    ArtCache& art_;
    mutable std::mutex roots_mu_;                      // guards roots_; lock order: roots_mu_ -> mu_
    std::vector<std::string> roots_;
    std::atomic<int64_t> roots_epoch_{0};              // bumped when a root is removed
    std::string walking_;                              // root being walked now (guarded by roots_mu_)
    std::condition_variable walk_cv_;                  // signalled (with roots_mu_) when a walk ends
    std::map<std::string, std::string> real_;          // root -> its real path when first seen (guarded by roots_mu_)
    int probe_timeout_sec_;
    std::mutex probe_mu_;
    std::map<std::string, std::shared_ptr<ProbeState>> probing_;   // root path -> last probe
    std::atomic<bool> scanning_{false}, paused_{false}, stop_{false}, requested_{false}, manual_{false};
    std::atomic<int> rescan_min_{360};                 // periodic rescan interval, 0 = off
    std::atomic<bool> retime_{false};                  // rescan_min_ changed: the loop recomputes its deadline
    std::atomic<int64_t> next_rescan_ms_{0};           // last computed periodic deadline (diagnostic)
    std::atomic<int64_t> seq_{0};
    std::mutex cv_mu_;
    std::condition_variable cv_;
    std::thread th_;
    std::mutex stats_mu_;
    ScanStats last_;
    mutable std::mutex prog_mu_;                       // phase / root strings of the progress
    std::string prog_phase_ = "idle", prog_root_;
    std::atomic<int> prog_roots_total_{0}, prog_roots_done_{0};
    std::atomic<int64_t> prog_unreadable_{0}, prog_seen_{0}, prog_done_{0}, prog_errors_{0}, prog_root_seen_{0}, prog_root_expected_{0};
    std::atomic<int64_t> prog_passes_{0}, prog_started_ms_{0}, prog_updated_ms_{0}, prog_finished_ms_{0};
    int64_t last_scan_ms_ = 0;
    std::vector<std::function<void()>> pending_;
    // Db::errors() when this walk began. More of them now: something was not read or not written, so nobody knows which
    // files are gone and whose id is free. The walk then ends without a verdict and changes nothing more; the next one says.
    int64_t db_errors_ = 0;
    std::atomic<bool> cut_{false};      // this pass did not see everything, so the files that wait for a verdict go on waiting
    bool again_ = false;                // this pass ended by an error (set_retry_ms). Scan thread only, like the next three.
    bool unseen_ = false, unseen_last_ = false;   // a place could not be read in this pass, in the last one. Twice in a row:
                                        // it may stay so, and the files do not wait for it any longer.
    // Roots that answer although their last walk met a read error, with the place of it. They are walked again when that place
    // answers, but a walk that began in this way and failed again is not repeated so before 15 minutes; and by set_retry_ms.
    struct IoFail { std::string path; int64_t not_before_ms = 0; };
    std::map<std::string, IoFail> io_failed_;
    int64_t retry_first_ms_ = 60000, retry_most_ms_ = 1024 * 60000;
    // Scan thread only, for one pass: files that wait for other roots, and rows whose path now has another content.
    std::vector<Held> held_other_;
    std::set<std::string> vacated_;
    std::set<std::string> just_gone_;   // rows this pass has marked missing
    // Rows (track_id) at whose place lies a changed file that this pass could not read. It may be another song, and a file with
    // the audio of the row may be the one that has moved: it waits (false) for three passes, then it has the row (true).
    std::map<std::string, bool> unread_;
    bool waits_for(const Row& c) const { auto u = unread_.find(c.track_id); return u != unread_.end() && !u->second; }
    bool place_lost(const Row& c) const { auto u = unread_.find(c.track_id); return c.status == "corrupt" || (u != unread_.end() && u->second); }
    // Scan thread only: files that brought the worker down, by root and path, in how many passes in a row. Read errors of the
    // disk do not count, and a restart begins anew.
    struct Crashes { int64_t size = 0, mtime_ns = 0, gen = 0; int count = 0; };
    std::map<std::pair<std::string, std::string>, Crashes> crashes_;
};

} // namespace fidenne
