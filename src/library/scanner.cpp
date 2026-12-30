// SPDX-License-Identifier: GPL-3.0-only
#include "scanner.hpp"
#include "probe.hpp"
#include "discover.hpp"
#include "../common/log.hpp"
#include "../common/util.hpp"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <set>
#include "platform/files.hpp"
#include "platform/fspath.hpp"
#include "platform/power.hpp"
#ifndef _WIN32
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace fidenne {

// ---------------- Ids ----------------
std::string Ids::mac26(const std::string& msg) const {
    Bytes m = hmac_sha256(secret_, msg);
    return base32_crockford(m.data(), m.size(), true).substr(0, 26);
}
std::string Ids::root_id(const std::string& p) const { return mac26("root\x1f" + p); }
std::string Ids::track_id(const std::string& root_id, const std::string& rel, int salt) const {
    auto nfc = utf8_nfc(rel);
    std::string key = "track\x1f" + root_id + "\x1f" + (nfc ? *nfc : rel);
    if (salt) key += "\x1f" + std::to_string(salt) + "\x1f" + to_hex(reinterpret_cast<const uint8_t*>(rel.data()), rel.size());
    return mac26(key);
}
std::string Ids::artist_id(const std::string& a) const { return mac26("artist\x1f" + utf8_fold_key(a)); }
std::string Ids::album_id(const std::string& aa, const std::string& al) const {
    return mac26("album\x1f" + utf8_fold_key(aa) + "\x1f" + utf8_fold_key(al));
}

// ---------------- WorkerClient ----------------
WorkerClient::~WorkerClient() { std::lock_guard<std::mutex> g(mu_); kill_worker(); }

void WorkerClient::cancel() {
    cancelled_ = true;
    std::lock_guard<std::mutex> child(child_mu_);
    // The request still owns the pipes and reaps its own child.
#ifdef _WIN32
    if (child_) child_->kill();
#else
    if (pid_ > 0) ::kill(pid_, SIGKILL);
#endif
}

#ifdef _WIN32
void WorkerClient::kill_worker() {
    std::lock_guard<std::mutex> child(child_mu_);
    child_.reset();
    pid_ = -1;
}

bool WorkerClient::spawn() {
    auto process = platform::Process::spawn({exe_, {}, true, true});
    if (!process) return false;
    std::lock_guard<std::mutex> child(child_mu_);
    child_ = std::move(process);
    pid_ = child_->pid();
    if (cancelled_) { child_->kill(); return false; }
    return true;
}
#else
void WorkerClient::kill_worker() {
    std::lock_guard<std::mutex> child(child_mu_);
    if (pid_ > 0) {
        ::kill(pid_, SIGKILL);
        int st;
        while (::waitpid(pid_, &st, 0) < 0 && errno == EINTR) {}
    }
    if (in_ >= 0) ::close(in_);
    if (out_ >= 0) ::close(out_);
    pid_ = -1; in_ = out_ = -1;
}

namespace {
int read_deadline(int fd, void* p, size_t n, int64_t deadline_ms);
}

bool WorkerClient::spawn() {
    int a[2], b[2], e[2];   // e: closes by itself when the program starts, says a byte when it cannot
    if (::pipe2(a, O_CLOEXEC) != 0) return false;
    if (::pipe2(b, O_CLOEXEC) != 0) { ::close(a[0]); ::close(a[1]); return false; }
    if (::pipe2(e, O_CLOEXEC) != 0) { for (int fd : {a[0], a[1], b[0], b[1]}) ::close(fd); return false; }
    pid_t p = ::fork();
    if (p < 0) { for (int fd : {a[0], a[1], b[0], b[1], e[0], e[1]}) ::close(fd); return false; }
    if (p == 0) {
        ::dup2(a[0], 0); ::dup2(b[1], 1);
        int devnull = ::open("/dev/null", O_WRONLY);
        if (devnull >= 0) ::dup2(devnull, 2);
        const char* argv[] = {exe_.c_str(), nullptr};
        ::execv(exe_.c_str(), const_cast<char* const*>(argv));
        ssize_t n;
        do n = ::write(e[1], "x", 1); while (n < 0 && errno == EINTR);
        ::_exit(127);
    }
    ::close(a[0]); ::close(b[1]); ::close(e[1]);
    in_ = a[1]; out_ = b[0];
    {
        std::lock_guard<std::mutex> child(child_mu_);
        pid_ = p;
        if (cancelled_) ::kill(pid_, SIGKILL);
    }
    char c;
    const bool started = read_deadline(e[0], &c, 1, mono_ms() + timeout_ms_) == 1;   // 1: the end, without a byte
    ::close(e[0]);
    if (!started || cancelled_) { kill_worker(); return false; }
    return true;
}

namespace {
bool write_all(int fd, const void* p, size_t n) {
    size_t put = 0;
    while (put < n) {
        ssize_t r = ::write(fd, static_cast<const char*>(p) + put, n - put);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        put += size_t(r);
    }
    return true;
}
// Read exactly n bytes before the deadline. 0 ok, 1 eof, 2 timeout.
int read_deadline(int fd, void* p, size_t n, int64_t deadline_ms) {
    size_t got = 0;
    while (got < n) {
        int64_t left = deadline_ms - mono_ms();
        if (left <= 0) return 2;
        struct pollfd pf{fd, POLLIN, 0};
        int pr = ::poll(&pf, 1, int(std::min<int64_t>(left, 1000)));
        if (pr < 0 && errno == EINTR) continue;
        if (pr == 0) continue;
        ssize_t r = ::read(fd, static_cast<char*>(p) + got, n - got);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return 1;
        got += size_t(r);
    }
    return 0;
}
} // namespace
#endif

namespace {
std::string str_of(const json& r, const char* k);
// The worker reads files from anywhere, so its reply is not trusted: json::value() on a wrong type in "art" (store_art,
// apply_probe) would end this process. The other keys are read with a type check where they are used.
bool art_well_typed(const json& r) {
    auto a = r.find("art");
    if (a == r.end() || !a->is_object()) return true;   // skipped by store_art
    for (const char* k : {"hash", "mime", "t256", "t1024"}) if (a->contains(k) && !(*a)[k].is_string()) return false;
    for (const char* k : {"w", "h"}) if (a->contains(k) && !(*a)[k].is_number_integer()) return false;
    return true;
}
// Yes, or no with a reason. Anything else is no answer about the file.
bool verdict_well_typed(const json& r) {
    auto ok = r.find("ok"), why = r.find("error");
    return ok != r.end() && ok->is_boolean() && (ok->get<bool>() || (why != r.end() && why->is_string()));
}
} // namespace

std::optional<json> WorkerClient::probe(const std::string& abs_path, std::string& outcome) {
    if (cancelled_) { outcome = "cancelled"; return std::nullopt; }
    if (!platform::is_absolute_path(abs_path) || abs_path.size() > 4096) { outcome = "protocol"; return std::nullopt; }
    return request(abs_path, outcome);
}

namespace {
bool ask_again(const std::string& outcome) { return outcome == "crashed" || outcome == "protocol" || outcome == "spawn_failed"; }
bool said(const std::optional<json>& r, const char* error) { return r && r->contains("error") && (*r)["error"] == error; }
} // namespace

std::string WorkerClient::fingerprint(const std::string& abs_path, bool* read, json* metadata) {
    if (read) *read = false;
    std::string outcome;
    if (!platform::is_absolute_path(abs_path) || abs_path.size() > 4096) return "-";
    auto r = request("F" + abs_path, outcome);
    if (read) *read = r && !said(r, "read_failed") && !said(r, "open_failed");
    std::string fp = r ? str_of(*r, "content_fp") : "";
    if (r && metadata) *metadata = std::move(*r);
    return fp.empty() ? "-" : fp;
}

std::optional<json> WorkerClient::request(const std::string& payload, std::string& outcome) {
    std::lock_guard<std::mutex> g(mu_);
    if (cancelled_) { outcome = "cancelled"; return std::nullopt; }
    auto failed = [&](const char* why) {
        kill_worker();
        if (cancelled_) outcome = "cancelled";
        else { outcome = why; ++restarts_; }
        return std::nullopt;
    };
    if (pid_ <= 0 && !spawn()) {
        if (cancelled_) return failed("spawn_failed");
        outcome = "spawn_failed";
        return std::nullopt;
    }
    if (cancelled_) return failed("cancelled");
    uint32_t n = uint32_t(payload.size());
    uint8_t lb[4] = {uint8_t(n >> 24), uint8_t(n >> 16), uint8_t(n >> 8), uint8_t(n)};
#ifdef _WIN32
    // The worker is idle class: it gets no processor time while normal work uses every core. The
    // time-out counts only once it had a chance to work: 1 s of CPU, or 120 s of wall time.
    const int64_t start = platform::mono_now_ms();
    const int64_t cpu_at_start = child_->cpu_time_ms();
    if (!child_->write_all(lb, 4) || !child_->write_all(payload.data(), n)) {
#else
    int64_t deadline = mono_ms() + timeout_ms_;
    if (!write_all(in_, lb, 4) || !write_all(in_, payload.data(), n)) {
#endif
        return failed("crashed");
    }
    uint8_t rb[4];
#ifdef _WIN32
    auto read_reply = [&](void* p, size_t size) {
        size_t have = 0;
        for (;;) {
            const int64_t slice = platform::mono_now_ms() + std::min(timeout_ms_, 2000);
            auto result = child_->read_exact(p, size, slice, &have);
            if (result == platform::IoResult::Ok) return 0;
            if (result != platform::IoResult::Timeout) return 1;
            const int64_t wall = platform::mono_now_ms() - start;
            if (platform::idle_worker_timed_out(wall, timeout_ms_, cpu_at_start, child_->cpu_time_ms())) return 2;
        }
    };
    int rc = read_reply(rb, 4);
#else
    int rc = read_deadline(out_, rb, 4, deadline);
#endif
    if (rc == 0) {
        uint32_t m = uint32_t(rb[0]) << 24 | uint32_t(rb[1]) << 16 | uint32_t(rb[2]) << 8 | rb[3];
        if (m == 0 || m > (8u << 20)) return failed("protocol");
        std::string body(m, '\0');
#ifdef _WIN32
        rc = read_reply(body.data(), m);
#else
        rc = read_deadline(out_, body.data(), m, deadline);
#endif
        if (rc == 0) {
            json j = json::parse(body, nullptr, false);
            if (j.is_discarded() || !j.is_object() || !art_well_typed(j) || !verdict_well_typed(j)) return failed("protocol");
            if (cancelled_) return failed("cancelled");
            outcome = "ok";
            return j;
        }
    }
    return failed(rc == 2 ? "timeout" : "crashed");
}

// ---------------- Scanner ----------------
Scanner::Scanner(Db& db, std::mutex& mu, const Ids& ids, WorkerClient& w, ArtCache& art, std::vector<std::string> roots, int pt)
    : db_(db), mu_(mu), ids_(ids), worker_(w), art_(art), roots_(std::move(roots)), probe_timeout_sec_(pt) {
    std::lock_guard<std::mutex> g(mu_);
    Stmt s = db_.prep("SELECT coalesce(max(change_seq),0) FROM tracks");
    if (s.step()) seq_ = s.i64(0);
}
Scanner::~Scanner() { stop(); }

void Scanner::start(bool full_first, int rescan_interval_min, int root_probe_sec) {
    {
        std::lock_guard<std::mutex> g(cv_mu_);
        requested_ = true;   // always scan once at start (incremental is cheap)
        rescan_min_ = rescan_interval_min < 0 ? 0 : rescan_interval_min;
        cv_.notify_all();
    }
    (void)full_first;
    th_ = std::thread([this, root_probe_sec] { loop(root_probe_sec); });
}

void Scanner::request_stop() {
    {
        std::lock_guard<std::mutex> g(cv_mu_);
        stop_ = true;
        cv_.notify_all();
    }
    worker_.cancel();
}

void Scanner::stop() {
    request_stop();
    if (th_.joinable()) th_.join();
}

void Scanner::set_rescan_interval_min(int minutes) {
    std::lock_guard<std::mutex> g(cv_mu_);
    rescan_min_ = minutes < 0 ? 0 : minutes;
    retime_ = true;
    cv_.notify_all();
}

bool Scanner::request_scan(ScanTrigger trigger) {
    if (scanning_) return false;
    {
        std::lock_guard<std::mutex> g(cv_mu_);
        (trigger == ScanTrigger::Manual ? manual_ : requested_) = true;
        cv_.notify_all();
    }
    return true;
}

void Scanner::set_paused(bool p) {
    std::lock_guard<std::mutex> g(cv_mu_);
    paused_ = p;
    cv_.notify_all();
}

void Scanner::loop(int root_probe_sec) {
    // 0 = no periodic pass (the setting's "off"); it used to mean a pass every loop turn.
    auto next_periodic = [this](int64_t now) { int m = rescan_min_; return m > 0 ? now + int64_t(m) * 60000 : INT64_MAX; };
    bool deferred = false;
    int64_t next_full = next_periodic(mono_ms());
    next_rescan_ms_ = next_full;
    int64_t next_probe = mono_ms() + int64_t(root_probe_sec) * 1000;
    int64_t retry_at = INT64_MAX, pause = retry_first_ms_;   // set_retry_ms
    bool paused_seen = paused_;
    while (!stop_) {
        const int64_t wait_from = mono_ms();
        // Sleep until the next probe, periodic pass or retry, capped at 60 s. Work deferred on
        // battery is retried once a second; a control word (or a pause change) wakes at once.
        int64_t due = std::min(next_probe, next_full);
        if (!paused_ && !deferred) due = std::min(due, retry_at);
        const int64_t cap = wait_from + ((deferred && !paused_) ? 1000 : int64_t(std::chrono::seconds(60).count()) * 1000);
        if (due > cap) due = cap;
        const int64_t wait_ms = due > wait_from ? due - wait_from : 0;
        {
            std::unique_lock<std::mutex> lk(cv_mu_);
            cv_.wait_for(lk, std::chrono::milliseconds(wait_ms), [&] {
                return stop_ || requested_ || manual_ || retime_ || paused_ != paused_seen;
            });
        }
        paused_seen = paused_;
        if (stop_) break;
        int64_t now = mono_ms();
        if (retime_.exchange(false)) { next_full = next_periodic(now); next_rescan_ms_ = next_full; }
        const bool manual = manual_.exchange(false);
        bool run = requested_.exchange(false) || manual;
        if (run) pause = retry_first_ms_;   // somebody asked for it
        if (now >= retry_at) run = true;
        if (now >= next_full) { run = true; next_full = next_periodic(now); next_rescan_ms_ = next_full; }
        if (now >= next_probe) {
            next_probe = now + int64_t(root_probe_sec) * 1000;
            // Every configured root is probed (FR-LIB-06): an online root that
            // stops answering, or comes back empty while it has tracks, goes
            // offline with its rows kept; an offline root that answers again
            // triggers an incremental rescan.
            if (!scanning_) {
                for (const std::string& configured : roots()) {
                    std::string root_id = ids_.root_id(configured);
                    std::string status;
                    int64_t tracks = 0;
                    {
                        std::lock_guard<std::mutex> g(mu_);
                        Stmt q = db_.prep("SELECT status FROM library_roots WHERE root_id=?1");
                        q.bind(1, root_id);
                        if (q.step()) status = q.text(0);
                        Stmt c = db_.prep("SELECT count(*) FROM tracks WHERE root_id=?1 AND status NOT IN ('offline','missing')");
                        c.bind(1, root_id); c.step(); tracks = c.i64(0);
                    }
                    int entries = 0, perr = 0;
                    RootState rs = probe_root(configured, &entries, &perr);
                    if (status == "offline" || status == "unreadable") {
                        // A root refused as moved answers the probe too (it is the symlink's target): it stays offline
                        // by its own state and starts no pass; it comes back when its real path is the pinned one again.
                        if (rs != RootState::Online || entries == 0) io_failed_.erase(configured);   // really away
                        else if (auto f = io_failed_.find(configured); root_moved(configured)) {}
                        else if (f == io_failed_.end()) { run = true; log::info("root_back_online", {{"root", root_id}}); }
                        else if (!paused_ && now >= f->second.not_before_ms && place_answers(configured, f->second.path)) {
                            run = true;
                            f->second.not_before_ms = now + 15 * retry_first_ms_;
                            log::info("root_retry", {{"root", root_id}});
                        }
                    } else if (status == "online") {
                        if (rs == RootState::Offline) mark_root_offline(root_id, configured, perr == EACCES || perr == EPERM ? "unreadable" : "unreachable");
                        else if (entries == 0 && tracks > 0) mark_root_offline(root_id, configured, "empty_mount");
                    }
                }
            }
        }
        // A manual pass also satisfies any automatic work deferred on battery.
        if ((run || deferred) && !paused_) {
            if (!platform::power_policy().allows_scan(manual)) { deferred = true; continue; }
            deferred = false;
            scan_all();
            retry_at = again_ ? mono_ms() + pause : INT64_MAX;
            pause = again_ ? std::min(pause * 4, retry_most_ms_) : retry_first_ms_;
        }
    }
}

struct Scanner::ProbeState { std::mutex m; std::condition_variable cv; bool done = false; bool ok = false; int err = 0; int entries = 0; };

int Scanner::blocked_probes() {
    std::lock_guard<std::mutex> g(probe_mu_);
    int n = 0;
    for (auto& [path, sh] : probing_) { std::lock_guard<std::mutex> h(sh->m); if (!sh->done) ++n; }
    return n;
}

Scanner::RootState Scanner::probe_root(const std::string& path, int* entries_out, int* err_out) {
    return timed_probe(path, [path](bool& ok, int& err, int& n) {
        DIR* d = ::opendir(path.c_str());
        if (!d) { err = errno; return; }
        errno = 0;
        while (dirent* e = ::readdir(d)) {
            if (std::strcmp(e->d_name, ".") == 0 || std::strcmp(e->d_name, "..") == 0) continue;
            if (++n >= 4) break;
        }
        err = errno;
        ok = err == 0;
        ::closedir(d);
    }, entries_out, err_out);
}

bool Scanner::place_answers(const std::string& root, const std::string& path) {
    return timed_probe(root + "\x1f" + "io", [path](bool& ok, int& err, int& n) {
        fileops::FileStat s{};
        if (fileops::lstat(path.c_str(), &s) != 0) { err = errno; ok = err == ENOENT || err == ENOTDIR; return; }
        ok = true;
        if (!S_ISDIR(s.st_mode)) return;
        DIR* d = ::opendir(path.c_str());
        err = errno;
        if (d) {   // to the end: the error may have come in the middle of the names
            errno = 0;
            while (::readdir(d)) ++n;
            err = errno;
            ::closedir(d);
        }
        ok = d && err == 0;
    }, nullptr, nullptr) == RootState::Online;
}

Scanner::RootState Scanner::timed_probe(const std::string& path, std::function<void(bool&, int&, int&)> work, int* entries_out, int* err_out) {
    if (err_out) *err_out = 0;
    // Run the blocking opendir/readdir on a detached thread so a dead NFS/SMB
    // mount cannot hang the scanner (IoLane-style timeout). A thread stuck in
    // the kernel cannot be cancelled, so a root whose last probe has not
    // returned gets no new thread: it stays offline until that probe finishes.
    std::shared_ptr<ProbeState> sh;
    {
        std::lock_guard<std::mutex> g(probe_mu_);
        auto it = probing_.find(path);
        if (it != probing_.end()) {
            std::lock_guard<std::mutex> h(it->second->m);
            if (!it->second->done) { if (err_out) *err_out = ETIMEDOUT; return RootState::Offline; }
        }
        sh = std::make_shared<ProbeState>();
        probing_[path] = sh;
    }
    std::thread([sh, work = std::move(work)] {
#ifdef FIDENNE_TEST_HOOKS
        // Simulates a mount stuck in the kernel: hold while the flag file exists.
        if (const char* f = std::getenv("FIDENNE_TEST_PROBE_HANG_FLAG"))
            while (fileops::access(f, F_OK) == 0) std::this_thread::sleep_for(std::chrono::milliseconds(200));
#endif
        bool ok = false; int err = 0, n = 0;
        work(ok, err, n);
        std::lock_guard<std::mutex> g(sh->m);
        sh->done = true; sh->ok = ok; sh->err = err; sh->entries = n;
        sh->cv.notify_all();
    }).detach();
    std::unique_lock<std::mutex> lk(sh->m);
    if (!sh->cv.wait_for(lk, std::chrono::seconds(probe_timeout_sec_), [&] { return sh->done; })) {
        log::warn("root_probe_timeout");
        if (err_out) *err_out = ETIMEDOUT;
        return RootState::Offline;
    }
    if (entries_out) *entries_out = sh->entries;
    if (err_out) *err_out = sh->err;
    return sh->ok ? RootState::Online : RootState::Offline;
}

bool Scanner::root_moved(const std::string& configured) {
    char rp[PATH_MAX];
    if (!fileops::realpath(configured.c_str(), rp)) return false;   // not resolvable: offline for its own reason, not "moved"
    std::lock_guard<std::mutex> g(roots_mu_);
    auto it = real_.find(configured);
    return it != real_.end() && !it->second.empty() && it->second != rp;
}

void Scanner::mark_root_offline(const std::string& root_id, const std::string& canonical, const char* reason) {
    std::lock_guard<std::mutex> rg(roots_mu_);
    if (std::find(roots_.begin(), roots_.end(), canonical) == roots_.end()) return;   // removed meanwhile
    std::lock_guard<std::mutex> g(mu_);
    Stmt r = db_.prep("INSERT INTO library_roots(root_id, canonical_path, status) VALUES(?1,?2,?3) "
                      "ON CONFLICT(root_id) DO UPDATE SET status=excluded.status");
    r.bind(1, root_id).bind(2, canonical).bind(3, std::string(reason) == "unreadable" ? "unreadable" : "offline");
    r.step();
    Stmt t = db_.prep("UPDATE tracks SET status='offline', change_seq=?2, updated_at=?3 WHERE root_id=?1 AND status='online'");
    t.bind(1, root_id).bind(2, next_seq()).bind(3, now_unix_sec());
    t.step();
    offline_reason_[root_id] = reason;
    log::warn("root_offline", {{"root", root_id}, {"reason", std::string(reason)}, {"tracks_kept", int64_t(db_.changes())}});
}

void Scanner::scan_all() {
    if (scanning_.exchange(true)) return;
    cut_ = again_ = unseen_ = false;   // before the list of roots is read: see remove_root()
    std::vector<std::string> roots = this->roots();
    log::info("scan_start", {{"roots", int64_t(roots.size())}});
    prog_roots_total_ = int(roots.size()); prog_roots_done_ = 0;
    prog_unreadable_ = 0;
    prog_seen_ = 0; prog_done_ = 0; prog_errors_ = 0; prog_root_seen_ = 0; prog_root_expected_ = 0;
    prog_started_ms_ = prog_updated_ms_ = now_unix_ms(); prog_finished_ms_ = 0;
    set_progress_phase("walk", "");
    held_other_.clear();
    vacated_.clear();
    just_gone_.clear();
    unread_.clear();
    const int64_t errors = db_.errors();
    for (auto& r : roots) { if (stop_) break; scan_root(r); ++prog_roots_done_; }
    // A walk ended early: nobody knows what has left its place. The files that wait for that stay without a row, and the
    // next pass decides; a new id now would be for good.
    if (cut_ || stop_ || db_.errors() != errors) held_other_.clear();
    if (!held_other_.empty()) {   // every root was walked: what is missing now is missing
        ScanStats more;
        db_errors_ = db_.errors();
        settle(held_other_, more, true);
        std::lock_guard<std::mutex> g(stats_mu_);
        last_.added += more.added; last_.updated += more.updated; last_.moved += more.moved;
        held_other_.clear();
    }
    if (db_.errors() != errors) again_ = true;
    unseen_last_ = unseen_;
    prog_finished_ms_ = prog_updated_ms_ = now_unix_ms();
    if (!again_ && !cut_ && !stop_) last_scan_ms_ = prog_finished_ms_;   // the last one that saw everything
    set_progress_phase("idle", "");
    ++prog_passes_;
    scanning_ = false;
    std::lock_guard<std::mutex> g(stats_mu_);
    log::info("scan_done", {{"seen", last_.seen}, {"probed", last_.probed}, {"added", last_.added},
                            {"updated", last_.updated}, {"moved", last_.moved}, {"removed", last_.removed}, {"corrupt", last_.corrupt}});
}

namespace {
bool is_gone_errno(int e) { return e == ENOENT || e == ENOTDIR; }   // every other error: it may well be there
#ifdef _WIN32
bool is_disconnect_errno(int e) { return e == EIO || e == ETIMEDOUT; }
#else
bool is_disconnect_errno(int e) { return e == EIO || e == ENOTCONN || e == ESTALE || e == EHOSTDOWN || e == ETIMEDOUT || e == ENODEV || e == ENOMEDIUM; }
#endif
}

// Two scans by hand within a second are one pass.
void Scanner::note_away(const std::string& root_id) {
    Away& a = away_[root_id];
    const int64_t now = mono_ms();
    if (a.passes > 0 && now - a.counted_ms < retry_first_ms_ / 2) return;
    ++a.passes;
    a.counted_ms = now;
}

bool Scanner::may_return(const Row& c) {
    auto a = away_.find(c.root_id);
    return c.status != "missing" && a != away_.end() && a->second.passes <= kAwayPasses && root_ids().count(c.root_id) > 0;
}

void Scanner::scan_root(const std::string& configured) {
    int64_t epoch;
    {   // check "still a root" and announce the walk in one step: remove_root() waits for exactly this walk
        std::lock_guard<std::mutex> g(roots_mu_);
        if (std::find(roots_.begin(), roots_.end(), configured) == roots_.end()) return;   // removed since the pass started
        walking_ = configured;
        epoch = roots_epoch_;   // read with the check: a remove_root() after this bumps it and the walk sees it
    }
    struct WalkGuard {
        Scanner& s;
        ~WalkGuard() { std::lock_guard<std::mutex> g(s.roots_mu_); s.walking_.clear(); s.walk_cv_.notify_all(); }
    } walk_guard{*this};
    std::string root_id = ids_.root_id(configured);
    char rp[PATH_MAX];
    bool resolved = fileops::realpath(configured.c_str(), rp) != nullptr;
    std::string canonical = resolved ? std::string(rp) : configured;
    if (resolved) {
        // The root must still be the folder it was when it was added / first walked: a symlink swapped in
        // behind its name would make the walk index files outside the tree the admin chose.
        bool moved = false;
        {
            std::lock_guard<std::mutex> g(roots_mu_);
            std::string& rec = real_[configured];
            if (rec.empty()) rec = canonical; else moved = rec != canonical;
        }
        if (moved) { note_away(root_id); mark_root_offline(root_id, configured, "moved"); return; }
    }
    // The folder this walk reads must still be the one it started in: checked at every directory, before every file
    // that is opened and before anything is committed (a swap cannot be told apart from a path by name alone).
    auto same_root = [&]() {
        if (!resolved) return true;
        char rp2[PATH_MAX];
        return fileops::realpath(canonical.c_str(), rp2) != nullptr && canonical == rp2;
    };
    ScanStats st;
    int64_t existing = 0;
    db_errors_ = db_.errors();
    {
        std::lock_guard<std::mutex> g(mu_);
        Stmt c = db_.prep("SELECT count(*) FROM tracks WHERE root_id=?1 AND status<>'missing'");
        c.bind(1, root_id); c.step(); existing = c.i64(0);
    }
    prog_root_seen_ = 0; prog_root_expected_ = existing;
    set_progress_phase("walk", root_id);
    {
        int perr = 0;
        if (probe_root(configured, nullptr, &perr) == RootState::Offline) {
            note_away(root_id);
            mark_root_offline(root_id, configured, perr == EACCES || perr == EPERM ? "unreadable" : "unreachable");
            return;
        }
    }

    int64_t gen;
    {
        std::lock_guard<std::mutex> g(mu_);
        // A number of its own for every walk, also after one that was ended early: what that one saw is not seen yet.
        Stmt r = db_.prep("INSERT INTO library_roots(root_id, canonical_path, status, last_seen_at, scan_gen) VALUES(?1,?2,'online',?3,1) "
                          "ON CONFLICT(root_id) DO UPDATE SET canonical_path=excluded.canonical_path, last_seen_at=excluded.last_seen_at, scan_gen=scan_gen+1");
        r.bind(1, root_id).bind(2, configured).bind(3, now_unix_sec());
        r.step();
        Stmt gq = db_.prep("SELECT scan_gen FROM library_roots WHERE root_id=?1");
        gq.bind(1, root_id); gq.step();
        gen = gq.i64(0);
    }

    bool aborted = false;
    const char* abort_reason = "";
    std::string failed_at;   // of an io_error
#ifdef _WIN32
    std::set<std::pair<uint64_t, uint64_t>> visited;
#else
    std::set<std::pair<dev_t, ino_t>> visited;
#endif
    // What the walk could not look at (relative; a folder stands for everything below it). Not seen is not gone.
    constexpr size_t kManyUnseen = 1000;       // from here on the whole root counts as not seen
    std::vector<std::string> unseen;
    auto not_seen = [&](const std::string& rel, int e) {
        if (unseen.size() <= kManyUnseen) unseen.push_back(rel);
        if (e == EACCES || e == EPERM) return;
        again_ = unseen_ = true;                   // too many open files, a connection that was reset, ...: it may pass
        if (!unseen_last_) cut_ = true;
    };
    std::vector<std::pair<std::string, int>> stack;   // rel dir, depth
    stack.push_back({"", 0});
    std::vector<Held> held, held_other;
    pending_.clear();
    auto trouble = [&] { return db_.errors() != db_errors_; };   // disk full, read error: see db_errors_
    while (!stack.empty() && !aborted && !stop_) {
        auto [rel_dir, depth] = stack.back();
        stack.pop_back();
        if (!same_root()) { aborted = true; abort_reason = "moved"; break; }   // the root may be swapped while a long walk runs
        std::string abs_dir = canonical + (rel_dir.empty() ? "" : "/" + rel_dir);
        DIR* d = ::opendir(abs_dir.c_str());
        if (!d) {
            int oe = errno;
            if (rel_dir.empty() && (oe == EACCES || oe == EPERM)) { aborted = true; abort_reason = "unreadable"; }
            else if (is_disconnect_errno(oe) || rel_dir.empty()) { aborted = true; abort_reason = "io_error"; failed_at = abs_dir; }
            else if (!is_gone_errno(oe)) {   // reported, not fatal: the rest of the root is indexed and the tracks under this folder stay
                ++prog_unreadable_;
                not_seen(rel_dir, oe);
            }
            continue;
        }
        fileops::FileStat dst{};
        if (fileops::fstat(::dirfd(d), &dst) == 0 && !visited.insert({dst.st_dev, dst.st_ino}).second) { ::closedir(d); continue; }
        dirent* e;
        while ((errno = 0, e = ::readdir(d)) != nullptr) {
            if (paused_ || stop_) { aborted = true; abort_reason = paused_ ? "paused" : "stopping"; break; }
            if (roots_epoch_.load(std::memory_order_relaxed) != epoch) {
                epoch = roots_epoch_;
                if (!has_root(configured)) { aborted = true; abort_reason = "removed"; break; }
            }
            std::string name = e->d_name;
            if (name == "." || name == ".." || name.empty() || name[0] == '.') continue;   // skip hidden + AppleDouble
            std::string rel = rel_dir.empty() ? name : rel_dir + "/" + name;
            std::string abs = canonical + "/" + rel;
            fileops::FileStat s{};
            if (fileops::lstat(abs.c_str(), &s) != 0) { if (is_disconnect_errno(errno)) { aborted = true; abort_reason = "io_error"; failed_at = abs; break; } if (!is_gone_errno(errno)) not_seen(rel, errno); continue; }
            if (S_ISLNK(s.st_mode)) {
                // Follow a symlink only when it resolves inside the root (no escape).
                char t[PATH_MAX];
                if (!fileops::realpath(abs.c_str(), t)) { if (!is_gone_errno(errno) && errno != ELOOP) not_seen(rel, errno); continue; }
                std::string target(t);
                if (target.compare(0, canonical.size(), canonical) != 0 || (target.size() > canonical.size() && target[canonical.size()] != '/')) continue;
                if (fileops::stat(abs.c_str(), &s) != 0) { if (!is_gone_errno(errno)) not_seen(rel, errno); continue; }
            }
            if (S_ISDIR(s.st_mode)) {
                if (is_nas_system_dir(name)) continue;   // @eaDir, #recycle, .snapshot, ...: never the user's library
                if (depth < 64) stack.push_back({rel, depth + 1});
                continue;
            }
            if (!S_ISREG(s.st_mode) || !is_indexed_extension(name)) continue;
            if (pending_.size() >= 200) {   // commit in short transactions, but never a batch read from another folder
                if (!same_root()) { aborted = true; abort_reason = "moved"; break; }
                flush_pending();
                if (trouble()) { aborted = true; abort_reason = "db_error"; break; }
            }
            ++st.seen;
            ++prog_seen_; ++prog_root_seen_; prog_updated_ms_ = now_unix_ms();
            int64_t size = s.st_size;
            int64_t mtime_ns = int64_t(s.st_mtim.tv_sec) * 1000000000LL + s.st_mtim.tv_nsec;
            bool existed = false, same = false, weak_fp = false; std::string status, tid;
            int64_t fails = 0;   // passes in a row in which this file could not be read
            // A thrown away copy whose place is filled again: maybe by the song it was a copy of (place_of).
            const char* twin = "status='missing' AND EXISTS(SELECT 1 FROM tracks o WHERE o.content_fp=tracks.content_fp AND length(o.content_fp)>1 "
                               "AND o.track_id<>tracks.track_id AND o.status<>'missing')";
            {
                std::lock_guard<std::mutex> g(mu_);
                Stmt q = db_.prep((std::string("SELECT file_size, mtime_ns, status, length(content_fp)<2, corrupt_fail_count, ") + twin +
                                   ", track_id FROM tracks WHERE root_id=?1 AND rel_path=?2").c_str());
                q.bind(1, root_id).bind_blob(2, rel.data(), rel.size());
                if (q.step()) {
                    existed = true; same = q.i64(0) == size && q.i64(1) == mtime_ns; status = q.text(2); weak_fp = q.i64(3) != 0;
                    tid = q.text(6);
                    fails = status == "corrupt" && !same && q.i64(1) != 0 ? 0 : q.i64(4);   // another file than the damaged one
                    if (status == "missing" && q.i64(4) > 0) same = false;   // it was damaged when it vanished: read it again
                    if (q.i64(5)) same = false;
                }
            }
            // An old index or silence: even at the same place, size and time alone cannot establish identity.
            // The worker's fingerprint reply also has the tags and audio region, without loading folder pictures.
            bool verified = true;
            if (same && weak_fp && status != "corrupt") {
                if (!same_root()) { aborted = true; abort_reason = "moved"; break; }
                json metadata;
                std::string fp = worker_.fingerprint(abs, &verified, &metadata);
                if (stop_) { aborted = true; abort_reason = "stopping"; break; }
                if (!verified) { if (fileops::access(abs.c_str(), R_OK) == 0) again_ = true; }   // keep the row as it was and retry
                else {
                    std::lock_guard<std::mutex> g(mu_);
                    auto at = row_at(root_id, rel);
                    same = at && metadata.contains("ok") && metadata["ok"] == true && weak_match(*at, size, mtime_ns, metadata);
                    if (same && at->fp.empty()) enqueue([this, tid, fp] {
                        Stmt u = db_.prep("UPDATE tracks SET content_fp=?2 WHERE track_id=?1");
                        u.bind(1, tid).bind(2, fp);
                        u.step();
                    });
                }
            }
            if (existed && same) {
                bool was_offline = verified && (status == "offline" || status == "missing");
                enqueue([this, root_id, rel, gen, was_offline] {
                    Stmt u = db_.prep(was_offline
                        ? "UPDATE tracks SET scan_gen=?3, status='online', missing_since=0, change_seq=?4, updated_at=?5 WHERE root_id=?1 AND rel_path=?2"
                        : "UPDATE tracks SET scan_gen=?3 WHERE root_id=?1 AND rel_path=?2");
                    u.bind(1, root_id).bind_blob(2, rel.data(), rel.size()).bind(3, gen);
                    if (was_offline) u.bind(4, next_seq()).bind(5, now_unix_sec());
                    u.step();
                });
                ++st.unchanged;
                ++prog_done_;
                continue;
            }
            if (!same_root()) { aborted = true; abort_reason = "moved"; break; }   // no tags, no art from a swapped-in tree
            std::string outcome;
            auto r = worker_.probe(abs, outcome);
            if (ask_again(outcome) && !stop_) r = worker_.probe(abs, outcome);   // killed for want of memory, for example
            if (stop_ || outcome == "cancelled") { aborted = true; abort_reason = "stopping"; break; }
            if (outcome == "spawn_failed") { aborted = true; abort_reason = "no_worker"; break; }
            ++st.probed;
            ++prog_done_;
            if (!r || !(*r)["ok"].is_boolean() || !(*r)["ok"].get<bool>()) {
                if (outcome != "ok") log::warn("worker_failed", {{"outcome", outcome}, {"restarts", int64_t(worker_.restarts())}});
                const bool closed = said(r, "open_failed"), unread = !r || said(r, "read_failed"), file = !r;
                if (fileops::lstat(abs.c_str(), &s) != 0 && errno == ENOENT) continue;   // moved away while it was read: not damaged
                // No permission is not damage either: without a time stamp it is read again in every pass.
                int64_t seen_ns = closed ? 0 : mtime_ns;
                if (unread) {
                    enqueue([this, root_id, rel, size, mtime_ns, gen, file] { not_read(root_id, rel, size, mtime_ns, gen, file); });
                    if (existed && status != "missing") unread_[tid] = fails >= 3;
                    if (fails < 3) {
                        again_ = unseen_ = true;
                        if (!unseen_last_) cut_ = true;
                    }
                } else enqueue([=] { mark_corrupt(root_id, rel, size, seen_ns, gen, existed); });
                ++st.corrupt;
                ++prog_errors_;
            } else {
                store_art(*r);   // takes mu_ itself; never inside a queued write
                json res = std::move(*r);
                if (res.contains("art") && res["art"].is_object()) { res["art"].erase("t256"); res["art"].erase("t1024"); }   // stored
                Held f{configured, canonical, root_id, rel, "", gen, false, "", ""};
                std::string take_id;
                bool other_root = false;
                switch (place_of(f, size, mtime_ns, res, same_root, take_id, other_root)) {
                case Place::InPlace: case Place::New:
                    enqueue([this, root_id, rel, size, mtime_ns, gen, res, existed, &st] { apply_probe(root_id, rel, size, mtime_ns, gen, res, existed, st); });
                    break;
                case Place::Take:
                    enqueue([this, f, take_id, size, mtime_ns, res, &st] { take_over(take_id, f, size, mtime_ns, res, st); });
                    break;
                case Place::Hold:
                    if (res.contains("content_fp") && res["content_fp"].is_string()) f.fp = res["content_fp"].get<std::string>();
                    f.title = str_of(res, "title"); f.artist = str_of(res, "artist");
                    (other_root ? held_other : held).push_back(std::move(f));
                    break;
                case Place::RootMoved: aborted = true; abort_reason = "moved"; break;
                }
                if (aborted) break;
            }
        }
        if (int re = errno; !aborted && re != 0) {   // the listing ended early
            if (is_disconnect_errno(re) || rel_dir.empty()) { aborted = true; abort_reason = "io_error"; failed_at = abs_dir; }
            else { ++prog_unreadable_; not_seen(rel_dir, re); }
        }
        ::closedir(d);
    }
    if (!aborted && !same_root()) { aborted = true; abort_reason = "moved"; }
    if (!aborted && stop_) { aborted = true; abort_reason = "stopping"; }   // between two folders: the rest was not looked at
    if (aborted && std::string(abort_reason) == "moved") pending_.clear();   // read before the swap or after it: not told apart, so none is kept
    else flush_pending();
    set_progress_phase("index", root_id);
    if (!aborted && trouble()) { aborted = true; abort_reason = "db_error"; }

    // Empty walk while the DB holds tracks for this root: treat as an unmounted
    // share, never as "all files deleted" (FR-LIB-06).
    if (!aborted && st.seen == 0 && existing > 0) { aborted = true; abort_reason = "empty_root"; }
    if (!aborted && !same_root()) { aborted = true; abort_reason = "moved"; }
    if (!aborted && probe_root(configured) == RootState::Offline) { aborted = true; abort_reason = "lost_during_scan"; }
    const int64_t not_before = io_failed_.count(configured) ? io_failed_[configured].not_before_ms : 0;
    io_failed_.erase(configured);
    if (aborted) {
        const std::string why = abort_reason;
        if (why == "paused" || why == "stopping" || why == "db_error" || why == "no_worker") cut_ = true;   // otherwise the root is away or gone
        if (why == "no_worker") again_ = true;
        if (why == "io_error") {
            again_ = unseen_ = true;
            if (!unseen_last_) cut_ = true;
            io_failed_[configured] = {failed_at, not_before};
        }
        if (std::string(abort_reason) == "paused" || std::string(abort_reason) == "stopping" || std::string(abort_reason) == "removed" ||
            why == "db_error" || why == "no_worker") {
            log::warn("scan_interrupted", {{"root", root_id}, {"reason", std::string(abort_reason)}});
        } else {
            note_away(root_id);
            mark_root_offline(root_id, configured, abort_reason);
        }
    } else {
        std::lock_guard<std::mutex> g(mu_);
        const auto gone_before = just_gone_;
        bool ok = db_.begin();
        if (ok && unseen.size() > kManyUnseen) {
            Stmt keep = db_.prep("UPDATE tracks SET scan_gen=?2 WHERE root_id=?1 AND scan_gen<?2");
            keep.bind(1, root_id).bind(2, gen);
            keep.step();
        } else if (ok) for (const std::string& rel : unseen) {   // not seen is not deleted: keep what the index held there and below it
            std::string pre = rel + "/";
            Stmt keep = db_.prep("UPDATE tracks SET scan_gen=?2 WHERE root_id=?1 AND scan_gen<?2 AND (substr(rel_path,1,?3)=?4 OR rel_path=?5)");
            keep.bind(1, root_id).bind(2, gen).bind(3, int64_t(pre.size())).bind_blob(4, pre.data(), pre.size()).bind_blob(5, rel.data(), rel.size());
            keep.step();
        }
        if (ok) st.removed = mark_missing(root_id, gen, &just_gone_);   // no playlist entry is ever removed here: only the person does that
        Stmt r = db_.prep("UPDATE library_roots SET status='online', scan_gen=?2, last_scan_at=?3, last_seen_at=?3 WHERE root_id=?1");
        r.bind(1, root_id).bind(2, gen).bind(3, now_unix_sec());
        if (ok) r.step();
        if (ok && trouble()) { db_.rollback(); ok = false; }
        if (!ok || !db_.commit()) {
            just_gone_ = gone_before;
            st.removed = 0;
            aborted = true;
            cut_ = true;
            log::warn("scan_interrupted", {{"root", root_id}, {"reason", std::string("db_error")}});
        } else {
            offline_reason_.erase(root_id);
            log::info("root_scanned", {{"root", root_id}, {"seen", st.seen}, {"removed", st.removed}, {"unreadable_dirs", int64_t(unseen.size())}});
        }
    }
    if (!aborted) {
        away_.erase(root_id);
        if (!cut_) settle(held, st, false);
        for (auto& f : held_other) held_other_.push_back(std::move(f));
    }
    std::lock_guard<std::mutex> g(stats_mu_);
    last_ = st;
}

void Scanner::enqueue(std::function<void()> write) {
    pending_.push_back(std::move(write));   // flushed by scan_root (every 200, after it has re-checked the root)
}

void Scanner::flush_pending() {
    if (pending_.empty()) return;
    std::lock_guard<std::mutex> g(mu_);
    // Nothing is written that was decided after a read that failed, and all of a batch or none of it.
    if (db_.errors() == db_errors_ && db_.begin()) {
        for (auto& w : pending_) w();
        if (db_.errors() == db_errors_) db_.commit(); else db_.rollback();
    }
    pending_.clear();
}

// ---------------- ids follow the recording ----------------
namespace {
std::string str_of(const json& r, const char* k) { auto i = r.find(k); return i != r.end() && i->is_string() ? i->get<std::string>() : std::string(); }
int64_t int_of(const json& r, const char* k) { auto i = r.find(k); return i != r.end() && i->is_number_integer() ? i->get<int64_t>() : 0; }

// The title of a file without one: its name without extension (stored, never logged).
std::string title_from_name(const std::string& rel) {
    std::string base = rel.substr(rel.rfind('/') == std::string::npos ? 0 : rel.rfind('/') + 1);
    std::string title = utf8_sanitize(base.substr(0, base.rfind('.')), 1024);
    auto n = utf8_nfc(title);
    return n ? *n : title;
}

bool strong(const std::string& fp) { return fp.size() > 1; }

// Decides between equal recordings only (one song on two albums, a file kept twice). A song that is in a playlist or left
// its place just now goes before a copy that was thrown away long ago; then the same tags, then what left just now, then the
// same file name, then the longer common end of the path, then the longer common beginning.
template <class Row> std::vector<size_t> likeness(const Row& c, bool now, const std::string& b, const json& r) {
    const std::string& a = c.rel;
    size_t end = 0, begin = 0;
    while (end < a.size() && end < b.size() && a[a.size() - 1 - end] == b[b.size() - 1 - end]) ++end;
    while (begin < a.size() && begin < b.size() && a[begin] == b[begin]) ++begin;
    size_t tags = c.title == str_of(r, "title") && c.artist == str_of(r, "artist") && c.album == str_of(r, "album");
    size_t name = a.substr(a.rfind('/') + 1) == b.substr(b.rfind('/') + 1);   // npos + 1 = 0
    return {size_t(c.listed || now), tags, size_t(now), name, end, begin};
}

const char* kRowCols = "track_id, root_id, rel_path, status, title, artist, codec, content_fp, file_size, mtime_ns, scan_gen, audio_bytes, duration_ms, album, "
                       "EXISTS(SELECT 1 FROM playlist_items p WHERE p.track_id=tracks.track_id), audio_offset";
template <class Row> Row row_from(Stmt& s) {
    Row c;
    c.track_id = s.text(0); c.root_id = s.text(1); c.rel = s.blob(2); c.status = s.text(3); c.title = s.text(4); c.artist = s.text(5);
    c.codec = s.text(6); c.fp = s.text(7); c.size = s.i64(8); c.mtime_ns = s.i64(9); c.gen = s.i64(10);
    c.audio_bytes = s.i64(11); c.duration_ms = s.i64(12); c.album = s.text(13); c.listed = s.i64(14) != 0; c.audio_offset = s.i64(15);
    return c;
}
} // namespace

std::optional<Scanner::Row> Scanner::row_at(const std::string& root_id, const std::string& rel) {
    Stmt s = db_.prep((std::string("SELECT ") + kRowCols + " FROM tracks WHERE root_id=?1 AND rel_path=?2").c_str());
    s.bind(1, root_id).bind_blob(2, rel.data(), rel.size());
    if (!s.step()) return std::nullopt;
    return row_from<Row>(s);
}

// A cleared fingerprint can be filled in only if the stored file description still fits. A file known to
// have no fingerprint cannot have become a strongly identified recording. Use the old name for an untagged move.
bool Scanner::weak_match(const Row& at, int64_t size, int64_t mtime_ns, const json& r) {
    if (strong(at.fp) || (!at.fp.empty() && strong(str_of(r, "content_fp")))) return false;
    const std::string title = str_of(r, "title");
    return at.size == size && at.mtime_ns == mtime_ns && at.audio_offset == int_of(r, "audio_offset") &&
           at.audio_bytes == int_of(r, "audio_bytes") && at.duration_ms == int_of(r, "duration_ms") && at.codec == str_of(r, "codec") &&
           at.artist == str_of(r, "artist") && at.album == str_of(r, "album") && at.title == (title.empty() ? title_from_name(at.rel) : title);
}

// Rows at other places that hold this recording. Tags alone are never enough. A row without a fingerprint (not looked at
// yet after an update, or silence) counts only when size, time stamp, audio region, length and tags are all the same.
// A crowd (more than 64 equal files in use, such as test tones): only the missing ones are given, not to look at every copy
// for every copy; which of them has moved is known when the walk has ended.
std::vector<Scanner::Row> Scanner::same_recording(const std::string& root_id, const std::string& rel, int64_t size, int64_t mtime_ns, const json& r, bool& crowd) {
    constexpr size_t kMany = 64;
    std::vector<Row> out;
    crowd = false;
    auto read = [&](Stmt& s, const std::function<bool(const Row&)>& ok) {
        while (s.step()) {
            Row c = row_from<Row>(s);
            if (!(c.root_id == root_id && c.rel == rel) && ok(c)) out.push_back(std::move(c));
        }
    };
    const std::string fp = str_of(r, "content_fp");
    if (strong(fp)) {
        for (const char* which : {"status='missing' ORDER BY 15 DESC, rowid LIMIT 64", "status IN ('online','offline','corrupt') LIMIT 66"}) {
            size_t before = out.size();
            Stmt s = db_.shared_read((std::string("SELECT ") + kRowCols + " FROM tracks WHERE content_fp=?1 AND length(content_fp)>1 AND " + which).c_str());
            s.bind(1, fp);
            read(s, [](const Row&) { return true; });
            if (which[6] == '=' || out.size() - before <= kMany) continue;
            crowd = true;
            out.resize(before);
        }
    }
    Stmt s = db_.shared_read((std::string("SELECT ") + kRowCols + " FROM tracks WHERE file_size=?1 AND length(content_fp)<2 AND mtime_ns=?2 AND audio_offset=?3 "
                       "AND audio_bytes=?4 AND duration_ms=?5 AND codec=?6 AND artist=?7 AND album=?8 ORDER BY status<>'missing', rowid LIMIT 64").c_str());
    s.bind(1, size).bind(2, mtime_ns).bind(3, int_of(r, "audio_offset")).bind(4, int_of(r, "audio_bytes")).bind(5, int_of(r, "duration_ms"))
     .bind(6, str_of(r, "codec")).bind(7, str_of(r, "artist")).bind(8, str_of(r, "album"));
    read(s, [&](const Row& c) { return weak_match(c, size, mtime_ns, r); });
    return out;
}

// Walk time: where the row of a file that is new or changed comes from. Hold = known only after the walk.
Scanner::Place Scanner::place_of(const Held& f, int64_t size, int64_t mtime_ns, const json& r, const std::function<bool()>& same_root,
                                 std::string& take_id, bool& other_root) {
    const std::string fp = str_of(r, "content_fp");
    Place fresh = Place::New;
    bool crowd = false;
    bool back = false;   // the place of a missing copy: it comes back, unless an equal song has left its own place for this one
    {
        std::lock_guard<std::mutex> g(mu_);
        auto at = row_at(f.root_id, f.rel);
        if (at && at->codec.empty()) fresh = Place::InPlace;     // never readable until now (still being copied, no permission)
        else if (at) {
            back = at->status == "missing" && strong(fp) && fp == at->fp;
            if (!back && ((strong(fp) && fp == at->fp) || weak_match(*at, size, mtime_ns, r))) return Place::InPlace;
        }
        if (back) fresh = Place::InPlace;
        else if (at && fresh == Place::New) {
            vacated_.insert(at->track_id);
            std::string id = at->track_id;
            int64_t gen = f.gen;
            enqueue([this, id, gen] {   // not missing: something is here, and settle() says what
                Stmt u = db_.prep("UPDATE tracks SET scan_gen=?2 WHERE track_id=?1");
                u.bind(1, id).bind(2, gen);
                u.step();
            });
            // Its song may be one that leaves another folder just now (two albums with the same file names that change places).
            auto known = same_recording(f.root_id, f.rel, size, mtime_ns, r, crowd);
            other_root = crowd || std::any_of(known.begin(), known.end(), [&](const Row& c) { return c.status != "missing" && c.root_id != f.root_id; });
            return Place::Hold;
        }
        if (same_recording(f.root_id, f.rel, size, mtime_ns, r, crowd).empty() && !crowd) return fresh;
    }
    if (!same_root()) return Place::RootMoved;
    flush_pending();   // what this walk has seen and given away so far
    std::vector<Row> found;
    std::map<std::string, std::string> root_paths;   // of the roots that are there
    {
        std::lock_guard<std::mutex> g(mu_);
        found = same_recording(f.root_id, f.rel, size, mtime_ns, r, crowd);
        Stmt q = db_.shared_read("SELECT root_id, canonical_path FROM library_roots WHERE status='online'");
        while (q.step()) root_paths[q.text(0)] = q.text(1);
    }
    const std::set<std::string> configured = root_ids();
    const Row* best = nullptr;
    std::vector<size_t> best_like;
    bool hold = false;
    for (const Row& c : found) {
        bool free = c.status == "missing", now = !free || just_gone_.count(c.track_id) > 0;
        if (back && !now) continue;
        if (free && at_home(c, f, root_paths)) continue;
        if (!free && (waits_for(c) || (place_lost(c) && root_paths.count(c.root_id)))) {
            // At its place lies a file that nobody can read, not this recording as far as anybody knows.
            free = !waits_for(c) && c.root_id == f.root_id && c.gen == f.gen;
            if (!free) { (c.root_id == f.root_id ? hold : other_root) = true; continue; }
        }
        if (free && c.root_id != f.root_id && configured.count(c.root_id) && !root_paths.count(c.root_id)) { other_root = true; continue; }   // added again, not walked yet
        if (!free && c.root_id == f.root_id) {
            fileops::FileStat s{};
            bool other_content = vacated_.count(c.track_id) > 0;
            int e = fileops::stat((f.canonical + "/" + c.rel).c_str(), &s) == 0 ? 0 : errno;
            if (e == 0 && c.gen == f.gen && !other_content) continue;      // seen in this walk and still there: this file is a copy
            free = !other_content && (e == ENOENT || e == ENOTDIR);        // also when it was moved after the walk had seen it
            if (!free) hold = true;   // a new spelling of the same name, no permission, other content: the end of the walk tells
        } else if (!free) {
            auto rp = root_paths.find(c.root_id);
            if (rp == root_paths.end()) { if (configured.count(c.root_id)) other_root = true; continue; }   // away, not vanished; or back and not walked yet
            if (!has_root(rp->second)) free = true;                        // no longer a folder of this library
            else {
                fileops::FileStat s{};
                if (fileops::stat((rp->second + "/" + c.rel).c_str(), &s) == 0 && s.st_size == c.size &&
                    int64_t(s.st_mtim.tv_sec) * 1000000000LL + s.st_mtim.tv_nsec == c.mtime_ns) continue;   // still there
                other_root = true;                                         // its own walk decides
            }
        }
        if (free && (!best || likeness(c, now, f.rel, r) > best_like)) { best = &c; best_like = likeness(c, now, f.rel, r); }
    }
    const bool sure = best && best_like[0];   // a discarded copy waits until it is known whether a better one has left its place
    if (!sure && crowd) { other_root = true; return Place::Hold; }   // after every root was walked
    if (!sure && (hold || other_root)) { other_root = other_root && !hold; return Place::Hold; }
    // This file must still be there after the other place was looked at. Found empty: a drive that left in between has
    // neither. Found in use: only two files that are there at the same time are copies, else it is one that moves.
    fileops::FileStat s{};
    if (fileops::stat((f.canonical + "/" + f.rel).c_str(), &s) != 0 || s.st_size != size) { other_root = false; return Place::Hold; }
    if (!best) return fresh;
    take_id = best->track_id;
    return Place::Take;
}

std::set<std::string> Scanner::root_ids() {
    std::set<std::string> out;
    for (auto& r : roots()) out.insert(ids_.root_id(r));
    return out;
}

// A missing song whose file lies at its place again, and the walk has not come to it yet (its folder was taken out and
// added again, the file was put back): the id is not free. Asks only folders that are there: another one may not answer.
bool Scanner::at_home(const Row& c, const Held& f, const std::map<std::string, std::string>& root_paths) {
    if (c.status != "missing" || c.rel.empty() || c.rel[0] == '\0') return false;
    auto p = root_paths.find(c.root_id);
    if (c.root_id != f.root_id && (p == root_paths.end() || !has_root(p->second))) return false;
    fileops::FileStat s{};
    return fileops::stat(((c.root_id == f.root_id ? f.canonical : p->second) + "/" + c.rel).c_str(), &s) == 0 && s.st_size == c.size &&
           int64_t(s.st_mtim.tv_sec) * 1000000000LL + s.st_mtim.tv_nsec == c.mtime_ns;
}

// After the walk of a root (other_roots: of all roots). First the files that take over a row, then the rest, so that a row
// is not overwritten by what now lies at its old place. A pass that is stopped here leaves them for the next one.
void Scanner::settle(std::vector<Held>& files, ScanStats& st, bool other_roots) {
    for (bool only_take : {true, false})
        for (Held& f : files) {
            if (f.done) continue;
            if (stop_ || paused_ || db_.errors() != db_errors_) return;
            {
                std::lock_guard<std::mutex> g(roots_mu_);
                if (std::find(roots_.begin(), roots_.end(), f.root) == roots_.end()) { f.done = true; continue; }
                if (other_roots) walking_ = f.root;   // remove_root() waits for this file (scan_root announced its own root)
            }
            f.done = settle_one(f, only_take, st);
            if (other_roots) { std::lock_guard<std::mutex> g(roots_mu_); walking_.clear(); walk_cv_.notify_all(); }
        }
}

bool Scanner::vanished(const Row& c) {
    std::string path;
    {
        std::lock_guard<std::mutex> g(mu_);
        Stmt q = db_.shared_read("SELECT canonical_path FROM library_roots WHERE root_id=?1 AND status='online'");
        q.bind(1, c.root_id);
        if (!q.step()) return false;
        path = q.text(0);
    }
    if (!has_root(path)) return true;
    fileops::FileStat s{};
    if (fileops::stat((path + "/" + c.rel).c_str(), &s) == 0 || (errno != ENOENT && errno != ENOTDIR)) return false;
    int entries = 0;
    return probe_root(path, &entries) == RootState::Online && entries > 0;   // not a drive that left just now
}

bool Scanner::settle_one(const Held& f, bool only_take, ScanStats& st) {
    std::set<std::string> gone;   // moved after the walk had seen them
    bool crowd = false;
    std::map<std::string, std::string> root_paths;
    {
        std::lock_guard<std::mutex> g(mu_);
        Stmt q = db_.shared_read("SELECT root_id, canonical_path FROM library_roots WHERE status='online'");
        while (q.step()) root_paths[q.text(0)] = q.text(1);
    }
    std::set<std::string> home;   // at_home(). Asked in look() only: a disk and roots_mu_ are not waited for while mu_ is held.
    auto free = [&](const Row& c) { return (c.status == "missing" && !home.count(c.track_id)) || vacated_.count(c.track_id) > 0 || gone.count(c.track_id) > 0 ||
                                               (!waits_for(c) && place_lost(c) && root_paths.count(c.root_id) > 0); };
    // waits: it may be the song at whose place lies a file that could not be read, or a song of a folder that is away just
    // now. sure: there is another one that leaves no doubt; a copy that was thrown away long ago is none.
    bool waits = false, sure = false;
    auto look = [&](int64_t size, int64_t mtime_ns, const json& r) {
        std::vector<Row> found;
        { std::lock_guard<std::mutex> g(mu_); found = same_recording(f.root_id, f.rel, size, mtime_ns, r, crowd); }
        for (const Row& c : found) if (at_home(c, f, root_paths)) home.insert(c.track_id);
        for (const Row& c : found) if (!free(c) && c.status != "offline" && vanished(c)) gone.insert(c.track_id);
        waits = std::any_of(found.begin(), found.end(), [&](const Row& c) { return !free(c) && (waits_for(c) || may_return(c)); });
        sure = std::any_of(found.begin(), found.end(), [&](const Row& c) { return free(c) && (c.listed || c.status != "missing" || just_gone_.count(c.track_id) > 0); });
        return std::any_of(found.begin(), found.end(), free);
    };
    if (only_take && strong(f.fp) && !look(-1, -1, json{{"content_fp", f.fp}})) return false;   // before the file is read again
    // The checks of the walk again: the root is the folder it was, and the file is inside it.
    const std::string abs = f.canonical + "/" + f.rel;
    auto inside = [&] {
        char a[PATH_MAX], b[PATH_MAX];
        if (!fileops::realpath(f.canonical.c_str(), a) || f.canonical != a || !fileops::realpath(abs.c_str(), b)) return false;
        return std::string(b).compare(0, f.canonical.size() + 1, f.canonical + "/") == 0;
    };
    fileops::FileStat s{};
    if (!inside() || fileops::stat(abs.c_str(), &s) != 0 || !S_ISREG(s.st_mode)) return true;   // gone again: the next pass sees it
    int64_t size = s.st_size, mtime_ns = int64_t(s.st_mtim.tv_sec) * 1000000000LL + s.st_mtim.tv_nsec;
    std::string outcome;
    auto r = worker_.probe(abs, outcome);
    if (ask_again(outcome) && !stop_) r = worker_.probe(abs, outcome);
    if (stop_ || outcome == "cancelled") return false;
    // Not read now, although the walk could: the file has no row yet, and the row at its place stays free for its own song.
    auto wait = [&] { again_ = true; return !only_take && leave_place(f); };
    if (!r || said(r, "read_failed")) return wait();
    bool ok = (*r)["ok"].get<bool>();
    if (ok) look(size, mtime_ns, *r);
    if (ok && waits && !sure) return wait();
    if (!inside()) return true;   // after the other places were looked at, as in place_of()
    if (ok) store_art(*r);
    std::lock_guard<std::mutex> g(mu_);
    auto at = row_at(f.root_id, f.rel);
    if (!ok) { mark_corrupt(f.root_id, f.rel, size, said(r, "open_failed") ? 0 : mtime_ns, f.gen, at.has_value()); return true; }
    const std::string fp = str_of(*r, "content_fp");
    bool in_place = at && ((strong(fp) && fp == at->fp) || weak_match(*at, size, mtime_ns, *r));
    std::string take_id;
    if (!in_place || at->status == "missing") {
        auto found = same_recording(f.root_id, f.rel, size, mtime_ns, *r, crowd);
        std::vector<size_t> best_like;
        for (const Row& c : found) {
            bool now = c.status != "missing" || just_gone_.count(c.track_id) > 0;
            if (!free(c) || (in_place && !now)) continue;   // a missing copy at its own place: see place_of()
            auto like = likeness(c, now, f.rel, *r);
            if (take_id.empty() || like > best_like) { take_id = c.track_id; best_like = like; }
        }
        if (take_id.empty() && only_take) return false;
    }
    if (db_.errors() != db_errors_ || !db_.begin()) return false;
    if (!take_id.empty()) take_over(take_id, f, size, mtime_ns, *r, st);
    else {
        if (at && !in_place) {
            in_place = same_song(*at, fp, f.rel, str_of(*r, "title"), str_of(*r, "artist"));
            if (!in_place) displace(*at);
        }
        apply_probe(f.root_id, f.rel, size, mtime_ns, f.gen, *r, in_place, st);
        if (at) vacated_.erase(at->track_id);
    }
    if (db_.errors() == db_errors_) return db_.commit();
    db_.rollback();
    return false;
}

// The better-rip exception is for two identified recordings only. Weak files require the full match above.
bool Scanner::same_song(const Row& at, const std::string& fp, const std::string& rel, const std::string& title, const std::string& artist) {
    return strong(at.fp) && strong(fp) && utf8_fold_key(title.empty() ? title_from_name(rel) : title) == utf8_fold_key(at.title) &&
           (artist.empty() || at.artist.empty() || utf8_fold_key(artist) == utf8_fold_key(at.artist));
}

bool Scanner::leave_place(const Held& f) {
    std::lock_guard<std::mutex> g(mu_);
    auto at = row_at(f.root_id, f.rel);
    if (!at || at->status == "missing" || (strong(f.fp) && f.fp == at->fp) || same_song(*at, f.fp, f.rel, f.title, f.artist)) return true;
    if (db_.errors() != db_errors_ || !db_.begin()) return false;
    displace(*at);
    just_gone_.insert(at->track_id);   // its own file may be another one of this pass
    if (db_.errors() == db_errors_) return db_.commit();
    db_.rollback();
    return false;
}

void Scanner::take_over(const std::string& track_id, const Held& f, int64_t size, int64_t mtime_ns, const json& r, ScanStats& st) {
    if (auto at = row_at(f.root_id, f.rel); at && at->track_id != track_id) displace(*at);
    Stmt u = db_.prep("UPDATE tracks SET root_id=?2, rel_path=?3 WHERE track_id=?1");
    u.bind(1, track_id).bind(2, f.root_id).bind_blob(3, f.rel.data(), f.rel.size());
    u.step();
    vacated_.erase(track_id);
    apply_probe(f.root_id, f.rel, size, mtime_ns, f.gen, r, true, st);
    ++st.moved;
}

// The place of this row belongs to another song now. The row stays as missing, under a path no file can have, and stays
// free to be taken over in this pass and later.
void Scanner::displace(const Row& at) {
    const std::string& track_id = at.track_id;
    vacated_.erase(track_id);
    Stmt d = db_.prep("DELETE FROM tracks WHERE track_id=?1 AND codec='' AND track_id NOT IN (SELECT track_id FROM playlist_items)");
    d.bind(1, track_id);
    d.step();
    if (db_.changes() > 0) return;   // never readable: there is nothing to keep
    std::string nowhere = std::string(1, '\0') + track_id;
    // A swap can displace an untagged file before its new place is settled. Keep the name that supplied its title
    // for weak_match(), still under an impossible path. A strong fingerprint needs no name.
    if (!strong(at.fp) && at.title == title_from_name(at.rel)) nowhere += "/" + at.rel.substr(at.rel.rfind('/') + 1);
    int64_t now = now_unix_sec();
    Stmt u = db_.prep("UPDATE tracks SET status='missing', missing_since=?3, rel_path=?2, change_seq=?4, updated_at=?3 WHERE track_id=?1");
    u.bind(1, track_id).bind_blob(2, nowhere.data(), nowhere.size()).bind(3, now).bind(4, next_seq());
    u.step();
}

// Everything of this root that the walk `gen` did not see. A file that was never readable has no name to keep.
int64_t Scanner::mark_missing(const std::string& root_id, int64_t gen, std::set<std::string>* gone) {
    Stmt d = db_.prep("DELETE FROM tracks WHERE root_id=?1 AND scan_gen<?2 AND status='corrupt' AND codec='' "
                      "AND track_id NOT IN (SELECT track_id FROM playlist_items)");
    d.bind(1, root_id).bind(2, gen);
    d.step();
    int64_t n = db_.changes(), now = now_unix_sec();
    Stmt q = db_.prep("SELECT track_id FROM tracks WHERE root_id=?1 AND scan_gen<?2 AND status<>'missing'");
    q.bind(1, root_id).bind(2, gen);
    while (gone && q.step()) gone->insert(q.text(0));
    Stmt u = db_.prep("UPDATE tracks SET status='missing', missing_since=?3, change_seq=?4, updated_at=?3 WHERE root_id=?1 AND scan_gen<?2 AND status<>'missing'");
    u.bind(1, root_id).bind(2, gen).bind(3, now).bind(4, next_seq());
    u.step();
    return n + db_.changes();
}

// The id comes from the path; a path whose id went away with its file gives a salted one.
bool Scanner::insert_row(const std::string& root_id, const std::string& rel, int64_t size, int64_t mtime_ns) {
    for (int i = 0; i < 12; ++i) {
        int salt = i;
        if (i >= 4) { Bytes b = random_bytes(3); salt = 4 + (int(b[0]) << 16 | int(b[1]) << 8 | int(b[2])); }
        Stmt s = db_.prep("INSERT INTO tracks(root_id, rel_path, track_id, added_at, status, file_size, mtime_ns) VALUES(?1,?2,?3,?4,'online',?5,?6)");
        s.bind(1, root_id).bind_blob(2, rel.data(), rel.size()).bind(3, ids_.track_id(root_id, rel, salt)).bind(4, now_unix_sec())
         .bind(5, size).bind(6, mtime_ns);
        s.step();
        if (s.ok()) return true;
    }
    return false;
}

void Scanner::not_read(const std::string& root_id, const std::string& rel, int64_t size, int64_t mtime_ns, int64_t gen, bool file) {
    const auto key = std::make_pair(root_id, rel);
    bool damaged = false;
    if (file) {
        Crashes& c = crashes_[key];
        if (c.size != size || c.mtime_ns != mtime_ns || c.gen != gen - 1) c.count = 0;   // not the walk before this one
        c = {size, mtime_ns, gen, c.count + 1};
        damaged = c.count >= 3;
    }
    if (!file || damaged) crashes_.erase(key);
    int64_t fails = 0;
    bool there = false, placeholder = false;
    {
        Stmt q = db_.prep("SELECT codec, status, corrupt_fail_count, file_size, mtime_ns FROM tracks WHERE root_id=?1 AND rel_path=?2");
        q.bind(1, root_id).bind_blob(2, rel.data(), rel.size());
        there = q.step();
        if (!q.ok()) return;
        if (there) {
            placeholder = q.text(0).empty();   // never readable until now
            const bool other = q.text(1) == "corrupt" && q.i64(4) != 0 && (q.i64(3) != size || q.i64(4) != mtime_ns);
            fails = other ? 0 : q.i64(2);
        }
    }
    if (!there || placeholder || damaged) mark_corrupt(root_id, rel, size, damaged ? mtime_ns : 0, gen, there);
    Stmt u = db_.prep("UPDATE tracks SET corrupt_fail_count=?3, scan_gen=?4 WHERE root_id=?1 AND rel_path=?2");
    u.bind(1, root_id).bind_blob(2, rel.data(), rel.size()).bind(3, fails + 1).bind(4, gen);
    u.step();
}

void Scanner::mark_corrupt(const std::string& root_id, const std::string& rel, int64_t size, int64_t mtime_ns, int64_t gen, bool existed) {
    if (!existed && !insert_row(root_id, rel, size, mtime_ns)) return;
    Stmt u = db_.prep("UPDATE tracks SET status='corrupt', missing_since=0, corrupt_fail_count=corrupt_fail_count+1, file_size=?3, mtime_ns=?4, "
                      "scan_gen=?5, change_seq=?6, updated_at=?7 WHERE root_id=?1 AND rel_path=?2");
    u.bind(1, root_id).bind_blob(2, rel.data(), rel.size()).bind(3, size).bind(4, mtime_ns).bind(5, gen).bind(6, next_seq()).bind(7, now_unix_sec());
    u.step();
}

void Scanner::store_art(const json& r) {
    if (!r.contains("art") || !r["art"].is_object()) return;
    const json& a = r["art"];
    std::string hash = a.value("hash", "");
    if (hash.size() != 64 || art_.has(hash)) return;
    auto t256 = base64url_decode(a.value("t256", "")), t1024 = base64url_decode(a.value("t1024", ""));
    if (!t256 || !t1024) return;
    art_.store(hash, a.value("mime", ""), a.value("w", 0), a.value("h", 0), *t256, *t1024);
}

void Scanner::apply_probe(const std::string& root_id, const std::string& rel, int64_t size, int64_t mtime_ns,
                          int64_t gen, const json& r, bool existed, ScanStats& st) {
    auto S = [&](const char* k) { return r.contains(k) && r[k].is_string() ? r[k].get<std::string>() : std::string(); };
    auto I = [&](const char* k) { return r.contains(k) && r[k].is_number_integer() ? r[k].get<int64_t>() : int64_t(0); };
    auto B = [&](const char* k) { return r.contains(k) && r[k].is_boolean() && r[k].get<bool>() ? int64_t(1) : int64_t(0); };
    std::string title = S("title");
    if (title.empty()) title = title_from_name(rel);
    std::string fp = S("content_fp");
    std::string artist = S("artist"), album = S("album"), album_artist = S("album_artist");
    std::string group_artist = album_artist.empty() ? artist : album_artist;
    std::string art_hash = r.contains("art") && r["art"].is_object() ? r["art"].value("hash", "") : "";
    int64_t now = now_unix_sec();
    const char* cols =
        "file_size=?3, mtime_ns=?4, status='online', missing_since=0, corrupt_fail_count=0, title=?5, artist=?6, album=?7, album_artist=?8, "
        "disc_no=?9, track_no=?10, year=?11, duration_ms=?12, codec=?13, sample_rate_hz=?14, bit_depth=?15, channels=?16, "
        "is_lossless=?17, is_dsd=?18, is_float=?19, audio_offset=?20, audio_bytes=?21, block_align=?22, seek_hint=?23, "
        "artwork_hash=?24, credits=?25, musicbrainz_id=?26, isrc=?27, album_id=?28, artist_id=?29, scan_gen=?30, "
        "change_seq=?31, updated_at=?32, content_fp=?33";
    auto bind_common = [&](Stmt& s) {
        s.bind(3, size).bind(4, mtime_ns).bind(5, title).bind(6, artist).bind(7, album).bind(8, album_artist)
         .bind(9, I("disc_no")).bind(10, I("track_no")).bind(11, S("year")).bind(12, I("duration_ms")).bind(13, S("codec"))
         .bind(14, I("sample_rate_hz")).bind(15, I("bit_depth")).bind(16, I("channels")).bind(17, B("is_lossless"))
         .bind(18, B("is_dsd")).bind(19, B("is_float")).bind(20, I("audio_offset")).bind(21, I("audio_bytes"))
         .bind(22, I("block_align")).bind(23, S("seek_hint")).bind(24, art_hash).bind(25, S("credits"))
         .bind(26, S("musicbrainz_id")).bind(27, S("isrc")).bind(28, ids_.album_id(group_artist, album))
         .bind(29, ids_.artist_id(group_artist)).bind(30, gen).bind(31, next_seq()).bind(32, now)
         .bind(33, fp.empty() ? std::string("-") : fp);
    };
    if (!existed && !insert_row(root_id, rel, 0, 0)) return;
    std::string sql = std::string("UPDATE tracks SET ") + cols + " WHERE root_id=?1 AND rel_path=?2";
    Stmt u = db_.prep(sql.c_str());
    u.bind(1, root_id).bind_blob(2, rel.data(), rel.size());
    bind_common(u);
    u.step();
    ++(existed ? st.updated : st.added);
}

// ---------------- dynamic roots (C-02) ----------------
std::vector<std::string> Scanner::roots() const {
    std::lock_guard<std::mutex> g(roots_mu_);
    return roots_;
}

bool Scanner::has_root(const std::string& path) const {
    std::lock_guard<std::mutex> g(roots_mu_);
    return std::find(roots_.begin(), roots_.end(), path) != roots_.end();
}

void Scanner::pin_root_real_path(const std::string& path) {
    std::lock_guard<std::mutex> g(roots_mu_);
    if (std::find(roots_.begin(), roots_.end(), path) != roots_.end()) real_[path] = path;
}

bool Scanner::add_root(const std::string& path, ScanTrigger trigger) {
    {
        std::lock_guard<std::mutex> g(roots_mu_);
        if (path.empty() || std::find(roots_.begin(), roots_.end(), path) != roots_.end()) return false;
        {
            std::lock_guard<std::mutex> db_lock(mu_);
            if (!db_.admit_root(ids_.root_id(path), path)) return false;
        }
        roots_.push_back(path);
        real_[path] = path;   // callers pass a canonical path
    }
    // Not request_scan(): that is ignored while a pass runs, and the new root must not wait for the next interval.
    {
        std::lock_guard<std::mutex> g(cv_mu_);
        (trigger == ScanTrigger::Manual ? manual_ : requested_) = true;
        cv_.notify_all();
    }
    log::info("root_added", {{"root", ids_.root_id(path)}});
    return true;
}

int64_t Scanner::remove_root(const std::string& path) {
    std::unique_lock<std::mutex> rg(roots_mu_);
    auto it = std::find(roots_.begin(), roots_.end(), path);
    if (it == roots_.end()) return -1;
    const size_t place = size_t(it - roots_.begin());
    const auto real = real_.find(path) == real_.end() ? std::string() : real_[path];
    roots_.erase(it);
    real_.erase(path);
    ++roots_epoch_;
    std::string root_id = ids_.root_id(path);
    // Only the walk of *this* root matters (it sees the epoch on every entry and stops at once);
    // a walk of another root keeps running and is not waited for.
    walk_cv_.wait(rg, [&] { return walking_ != path; });
    if (std::find(roots_.begin(), roots_.end(), path) != roots_.end()) return 0;   // added again meanwhile
    int64_t n = 0;
    {
        std::lock_guard<std::mutex> g(mu_);
        const int64_t errors = db_.errors();
        bool ok = db_.begin();
        if (ok) {
            n = mark_missing(root_id, INT64_MAX);
            Stmt dr = db_.prep("DELETE FROM library_roots WHERE root_id=?1");
            dr.bind(1, root_id); dr.step();
        }
        if (ok && db_.errors() != errors) { db_.rollback(); ok = false; }
        if (!ok || !db_.commit()) {
            // No scan walks a folder that is not in the list, so its songs would be offered for ever: it stays.
            roots_.insert(roots_.begin() + std::ptrdiff_t(std::min(place, roots_.size())), path);
            if (!real.empty()) real_[path] = real;
            if (scanning_) {
                cut_ = true;   // the pass that runs has left it out
                std::lock_guard<std::mutex> cg(cv_mu_);
                requested_ = true;
                cv_.notify_all();
            }
            log::error("root_not_removed", {{"root", root_id}});
            return -2;
        }
        offline_reason_.erase(root_id);
        ++seq_;   // clients that sync by change_seq re-read the library
    }
    {
        std::lock_guard<std::mutex> g(probe_mu_);
        probing_.erase(path);
        probing_.erase(path + "\x1f" + "io");
    }
    log::info("root_removed", {{"root", root_id}, {"tracks", n}});
    return n;
}

std::vector<RootStatus> Scanner::root_status() {
    std::vector<RootStatus> out;
    std::string cur;
    {
        std::lock_guard<std::mutex> g(prog_mu_);
        cur = scanning_ ? prog_root_ : std::string();
    }
    for (const std::string& path : roots()) {
        RootStatus r;
        r.path = path;
        r.root_id = ids_.root_id(path);
        r.state = "scanning";   // no row yet: queued for its first scan
        r.scanning = !cur.empty() && cur == r.root_id;
        std::lock_guard<std::mutex> g(mu_);
        Stmt q = db_.prep("SELECT status, last_scan_at FROM library_roots WHERE root_id=?1");
        q.bind(1, r.root_id);
        if (q.step()) { r.state = q.text(0); r.last_scan_ms = q.i64(1) * 1000; }
        if (r.state == "offline" || r.state == "unreadable") {
            auto why = offline_reason_.find(r.root_id);
            if (why != offline_reason_.end()) r.reason = why->second;
        }
        Stmt c = db_.prep("SELECT count(*) FROM tracks WHERE root_id=?1 AND status='online'");
        c.bind(1, r.root_id);
        if (c.step()) r.tracks = c.i64(0);
        out.push_back(std::move(r));
    }
    return out;
}

void Scanner::set_progress_phase(const char* phase, const std::string& root_id) {
    std::lock_guard<std::mutex> g(prog_mu_);
    prog_phase_ = phase;
    prog_root_ = root_id;
}

ScanProgress Scanner::progress() const {
    ScanProgress p;
    p.scanning = scanning_;
    p.paused = paused_;
    {
        std::lock_guard<std::mutex> g(prog_mu_);
        p.phase = p.scanning ? prog_phase_ : "idle";
        p.root_id = p.scanning ? prog_root_ : std::string();
    }
    p.roots_total = prog_roots_total_;
    p.roots_done = prog_roots_done_;
    p.files_seen = prog_seen_;
    p.files_done = prog_done_;
    p.errors = prog_errors_;
    p.dirs_unreadable = prog_unreadable_;
    p.root_files_seen = prog_root_seen_;
    p.root_files_expected = prog_root_expected_;
    p.started_ms = prog_started_ms_;
    p.updated_ms = prog_updated_ms_;
    p.finished_ms = prog_finished_ms_;
    p.passes_finished = prog_passes_;
    return p;
}

bool Scanner::regenerate_artwork(const std::string& hash) {
    std::string root, rel;
    {
        std::lock_guard<std::mutex> g(mu_);
        Stmt s = db_.shared_read("SELECT t.rel_path, r.canonical_path FROM tracks t JOIN library_roots r ON r.root_id=t.root_id "
                          "WHERE t.artwork_hash=?1 AND t.status='online' AND r.status='online' LIMIT 1");
        s.bind(1, hash);
        if (!s.step()) return false;
        rel = s.blob(0); root = s.text(1);
    }
    std::string outcome;
    auto r = worker_.probe(root + "/" + rel, outcome);
    if (!r || !r->contains("art")) return false;
    store_art(*r);
    return art_.has(hash);
}

json Scanner::status_json() {
    json j;
    j["scanning"] = bool(scanning_);
    j["paused"] = bool(paused_);
    j["last_scan_ms"] = last_scan_ms_;
    std::lock_guard<std::mutex> g(stats_mu_);
    j["last"] = {{"seen", last_.seen}, {"probed", last_.probed}, {"unchanged", last_.unchanged}, {"added", last_.added},
                 {"updated", last_.updated}, {"moved", last_.moved}, {"removed", last_.removed}, {"corrupt", last_.corrupt}};
    j["worker_restarts"] = worker_.restarts();
    j["blocked_probes"] = blocked_probes();
    return j;
}

} // namespace fidenne
