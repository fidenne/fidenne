// SPDX-License-Identifier: Apache-2.0
// library.db: which backup is used, which ones are kept, what is put aside. The starts of the real daemon on a full
// disk, after a power cut and without permission are in tests/recovery/db_keep.py.
#include "common/util.hpp"
#include "library/db.hpp"
#include "library/library.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <fstream>
#include <functional>
#include <mutex>
#include <sqlite3.h>
#include <string>
#include <sys/stat.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif
#include <unistd.h>
#include <vector>

using namespace fidenne;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

static std::vector<std::string> names(const std::string& dir, const std::string& start = "") {
    std::vector<std::string> v;
    if (DIR* d = ::opendir(dir.c_str())) {
        while (dirent* e = ::readdir(d)) if (e->d_name[0] != '.' && std::string(e->d_name).rfind(start, 0) == 0) v.push_back(e->d_name);
        ::closedir(d);
    }
    std::sort(v.begin(), v.end());
    return v;
}
static bool exists(const std::string& p) { return ::access(p.c_str(), F_OK) == 0; }
static void write(const std::string& p, const std::string& s) { std::ofstream(p, std::ios::binary) << s; }
static std::string slurp(const std::string& p) { std::ifstream f(p, std::ios::binary); return {std::istreambuf_iterator<char>(f), {}}; }
static int64_t lists(Db& db) { Stmt s = db.prep("SELECT count(*) FROM playlists"); return s.step() ? s.i64(0) : -1; }
static int64_t lists_in(const std::string& p) { Db b; return b.open_backup(p) ? lists(b) : -1; }
static void add_list(Db& db, const std::string& id) { db.exec(("INSERT INTO playlists VALUES('" + id + "','L',1,1)").c_str()); }

struct Fx {
    std::string dir, path, backups;
    LibraryOpenReport rep;
    Fx() {
        char t[] = "/tmp/fidenne lib #1 50% ?.XXXXXX";   // characters that mean something in a file: URI
        dir = ::mkdtemp(t);
        path = dir + "/library.db";
        backups = dir + "/backups";
    }
    ~Fx() { std::system(("rm -rf '" + dir + "'").c_str()); }
    bool open(Db& db) { return open_library_db(db, path, backups, rep); }
    void backup(Db& db) { ::usleep(2000); CHECK(backup_library_db(db, backups, "test")); }
    void damage() { std::string s = slurp(path); for (size_t i = 8192; i + 1024 < s.size(); i += 8192) s.replace(i, 1024, std::string(1024, '\xde')); write(path, s); }
};

static void rotation() {
    Fx fx;
    {
        Db db;
        CHECK(fx.open(db) && fx.rep.outcome == "created" && fx.rep.need_full_rescan);
        for (int i = 0; i < 5; ++i) fx.backup(db);
        CHECK(names(fx.backups).size() == 3);
        add_list(db, "a");
        for (int i = 0; i < 5; ++i) fx.backup(db);
        auto n = names(fx.backups);
        CHECK(n.size() == 6 && lists_in(fx.backups + "/" + n[2]) == 0 && lists_in(fx.backups + "/" + n[3]) == 1);
        // The playlists are gone, for whatever reason: ten more backups leave the three good ones alone.
        std::vector<std::string> good(n.begin() + 3, n.end());
        db.exec("DELETE FROM playlists");
        for (int i = 0; i < 10; ++i) fx.backup(db);
        n = names(fx.backups);
        CHECK(n.size() == 6 && std::vector<std::string>(n.begin(), n.begin() + 3) == good);
        // One that cannot be read is neither counted nor deleted.
        write(fx.backups + "/library-0000000000001.db", "no database");
        for (int i = 0; i < 4; ++i) fx.backup(db);
        CHECK(names(fx.backups).size() == 7 && exists(fx.backups + "/library-0000000000001.db"));
    }
    fx.damage();
    {   // The newest backups are empty: the newest one with playlists is used.
        Db db;
        CHECK(fx.open(db) && fx.rep.outcome == "restored_backup" && fx.rep.need_full_rescan && lists(db) == 1);
        CHECK(library_put_aside(fx.path).size() == 1 && !exists(fx.path + ".restore"));
    }
    {
        Db db;
        CHECK(fx.open(db) && fx.rep.outcome == "ok" && !fx.rep.need_full_rescan && lists(db) == 1);
        for (auto& f : names(fx.backups)) CHECK(f.size() == std::string("library-0000000000001.db").size());   // no -wal or -shm was left there
    }
}

static void put_aside() {
    Fx fx;
    { Db db; CHECK(fx.open(db)); add_list(db, "a"); }
    std::vector<std::string> damaged;
    for (int i = 0; i < 4; ++i) {   // several within one second: each has its own name
        fx.damage();
        damaged.push_back(slurp(fx.path));
        write(fx.path + "-wal", "wal " + std::to_string(i));
        write(fx.path + "-shm", "shm");
        Db db;
        CHECK(fx.open(db) && fx.rep.outcome == "moved_broken" && fx.rep.need_full_rescan && lists(db) == 0);
        add_list(db, "b" + std::to_string(i));
    }
    auto a = library_put_aside(fx.path);
    CHECK(a.size() == 4);
    for (auto& d : damaged) {
        size_t same = 0;
        for (auto& n : a) same += slurp(fx.dir + "/" + n) == d && exists(fx.dir + "/" + n + "-wal") && exists(fx.dir + "/" + n + "-shm");
        CHECK(same == 1);
    }
    // Stopped after the damaged file was moved and before its -wal was: the -wal follows it.
    std::string last = fx.dir + "/library.db.broken-99991231-235959";
    ::rename(fx.path.c_str(), last.c_str());
    write(fx.path + "-wal", "its wal");
    { Db db; CHECK(fx.open(db) && slurp(last + "-wal") == "its wal" && fx.rep.outcome == "moved_broken"); }
    // Stopped before the copy of the backup got its name.
    { Db db; CHECK(fx.open(db)); add_list(db, "c"); fx.backup(db); }
    ::rename(fx.path.c_str(), (last + "-2").c_str());
    std::string copy = slurp(fx.backups + "/" + names(fx.backups).back());
    write(fx.path + ".restore", copy);
    { Db db; CHECK(fx.open(db) && fx.rep.outcome == "restored_backup" && lists(db) == 1 && !exists(fx.path + ".restore")); }
    // Stopped before the damaged file was moved: the copy is not needed, library.db is as it was.
    { Db db; CHECK(fx.open(db)); add_list(db, "d"); }
    write(fx.path + ".restore", copy);
    { Db db; CHECK(fx.open(db) && fx.rep.outcome == "ok" && lists(db) == 2 && !exists(fx.path + ".restore")); }
}

// A damaged library.db, and nobody can say whether there is a good backup: nothing happens until that is known.
static void backup_unknown() {
    if (::getuid() == 0) { std::printf("NOT_RUN: root may read everything\n"); return; }
    Fx fx;
    { Db db; CHECK(fx.open(db)); add_list(db, "a"); fx.backup(db); }
    fx.damage();
    std::string was = slurp(fx.path), b = fx.backups + "/" + names(fx.backups)[0];
    for (const std::string& p : {fx.backups, b}) {
        ::chmod(p.c_str(), 0);
        { Db db; CHECK(!fx.open(db) && fx.rep.error == "no_access" && slurp(fx.path) == was && library_put_aside(fx.path).empty()); }
        ::chmod(p.c_str(), 0700);
    }
    { Db db; CHECK(fx.open(db) && fx.rep.outcome == "restored_backup" && lists(db) == 1); }
    write(b + ".tmp", "half a backup");
    write(b + ".tmp-journal", "x");
    { Db db; CHECK(fx.open(db)); fx.backup(db); }
    CHECK(names(fx.backups).size() == 2);
}

static void not_damaged() {
    Fx fx;
    {   // The creation did not get far: it just goes on, nothing is put aside.
        write(fx.path, "");
        Db db;
        CHECK(fx.open(db) && fx.rep.outcome == "created" && library_put_aside(fx.path).empty());
        add_list(db, "a");
        fx.backup(db);
    }
    {   // Emptied, and there is a backup: not a new library.
        write(fx.path, "");
        ::unlink((fx.path + "-wal").c_str());
        Db db;
        CHECK(fx.open(db) && fx.rep.outcome == "restored_backup" && lists(db) == 1);
    }
    std::system(("rm -rf '" + fx.backups + "' '" + fx.dir + "'/library.db.*").c_str());
    {   // Emptied with a -wal that has something in it: SQLite would delete the -wal.
        { Db db; CHECK(fx.open(db)); }
        write(fx.path, "");
        write(fx.path + "-wal", "something");
        Db db;
        CHECK(fx.open(db) && fx.rep.outcome == "moved_broken");
        auto a = library_put_aside(fx.path);
        CHECK(a.size() == 1 && slurp(fx.dir + "/" + a[0] + "-wal") == "something");
    }
    // Another program's database, and a newer library: stop, not one byte changes.
    for (bool newer : {false, true}) {
        ::unlink(fx.path.c_str());
        { Db db; db.open(fx.path, true); db.exec(newer ? "CREATE TABLE schema_meta(k TEXT, v TEXT); INSERT INTO schema_meta VALUES('schema_version','99')" : "CREATE TABLE x(y)"); }
        std::string was = slurp(fx.path);
        Db db;
        CHECK(!fx.open(db) && fx.rep.error == (newer ? "newer_version" : "unknown_layout") && slurp(fx.path) == was && !exists(fx.path + "-wal"));
    }
}

// The songs of a playlist, read by a connection without faults.
static std::vector<std::string> songs(Db& db, const std::string& pid) {
    std::vector<std::string> v;
    Stmt s = db.prep("SELECT track_id FROM playlist_items WHERE playlist_id=?1 ORDER BY position");
    s.bind(1, pid);
    while (s.step()) v.push_back(s.text(0));
    return v;
}
static std::string song_id(int i) { std::string n = std::to_string(i); return std::string(26 - n.size(), 'a') + n; }
static void add_songs(Db& db, int n) {
    db.begin();
    for (int i = 0; i < n; ++i)
        db.exec(("INSERT INTO tracks(track_id,root_id,rel_path,file_size,mtime_ns,status) VALUES('" + song_id(i) + "','r','" + std::to_string(i) + "',1,1,'online')").c_str());
    db.commit();
}

// "Saved" is only said when it is saved, and what cannot be saved changes nothing: not one song less, not one twice.
static void edits() {
    Fx fx;
    Db db;
    std::mutex mu;
    CHECK(fx.open(db));
    add_songs(db, 300);
    Library lib(db, mu);
    std::string code;
    auto made = lib.playlist_create("L", code);
    CHECK(made.has_value());
    if (!made) return;
    const std::string pid = *made;
    for (int i = 0; i < 200; ++i) CHECK(lib.playlist_mutate(pid, "add", song_id(i), -1, code));
    auto want = songs(db, pid);
    CHECK(want.size() == 200);
    auto edit = [&](const char* op, const std::string& t, int64_t pos, const char* what) {
        auto next = want;
        if (std::string(op) == "add") next.insert(next.begin() + pos, t);
        else if (std::string(op) == "remove") next.erase(next.begin() + pos);
        else { next.erase(std::find(next.begin(), next.end(), t)); next.insert(next.begin() + pos, t); }
        code.clear();
        bool ok = lib.playlist_mutate(pid, op, t, pos, code);
        sqlite3_progress_handler(db.raw(), 0, nullptr, nullptr);
        sqlite3_commit_hook(db.raw(), nullptr, nullptr);
        bool same = songs(db, pid) == (ok ? next : want), closed = sqlite3_get_autocommit(db.raw()) != 0, told = ok || code == "busy";
        if (!same || !closed || !told) std::printf("  %s, %s: said %s%s, %zu songs of %zu\n", what, op, ok ? "saved" : "refused ", code.c_str(), songs(db, pid).size(), want.size());
        CHECK(same); CHECK(closed); CHECK(told);
        want = songs(db, pid);
        return ok;
    };
    // The disk is full when it is written down.
    for (const char* op : {"add", "remove", "move"}) {
        sqlite3_commit_hook(db.raw(), [](void*) { return 1; }, nullptr);
        CHECK(!edit(op, op[0] == 'a' ? song_id(250) : want[20], 20, "commit fails"));
        CHECK(edit(op, op[0] == 'a' ? song_id(250) : want[20], 20, "afterwards"));
    }
    // No room for one more page: at some song the list does not fit any more.
    db.exec("VACUUM");
    db.exec(("PRAGMA max_page_count=" + [&] { Stmt s = db.prep("PRAGMA page_count"); s.step(); return s.text(0); }()).c_str());
    int refused = 0;
    for (int i = 0; i < 120 && refused < 3; ++i) refused += !edit("add", song_id(200 + i % 100), 0, "no page left");
    CHECK(refused == 3);
    code.clear();
    int none = 0;
    for (int i = 0; i < 200 && !none; ++i) if (!lib.playlist_create("filler " + std::to_string(i), code)) { ++none; CHECK(code == "busy"); }
    CHECK(none == 1);
    db.exec("PRAGMA max_page_count=1000000");
    // Reading or writing stops half way, wherever that is.
    int stopped = 0;
    for (int at = 5; at < 12000; at += at < 400 ? 5 : 97)
        for (const char* op : {"move", "add", "remove"}) {
            sqlite3_progress_handler(db.raw(), at, [](void*) { return 1; }, nullptr);
            stopped += !edit(op, op[0] == 'a' ? song_id(299) : want[3], op[0] == 'm' ? 150 : 3, "stopped half way");
        }
    CHECK(stopped > 100);
    // A list that was read in part is not shown as if it were all of it.
    int whole = 0, no = 0;
    for (int at = 5; at < 12000; at += at < 400 ? 5 : 97) {
        sqlite3_progress_handler(db.raw(), at, [](void*) { return 1; }, nullptr);
        code.clear();
        auto r = lib.playlist_list("", 100, code);
        sqlite3_progress_handler(db.raw(), 0, nullptr, nullptr);
        bool all = false;
        if (r) for (auto& p : (*r)["items"]) all = all || (p["playlist_id"] == pid && p["track_ids"].size() == want.size());
        CHECK(r ? all : code == "busy");
        ++(r ? whole : no);
    }
    CHECK(whole > 0 && no > 0);
}

// library.db is damaged while the Core runs. Its copies are damaged too: they are no backups and push none out.
static void backup_of_damaged() {
    Fx fx;
    int64_t page = 0;
    {
        Db db;
        CHECK(fx.open(db));
        add_songs(db, 300);
        add_list(db, "a");
        for (int i = 0; i < 3; ++i) fx.backup(db);
        Stmt s = db.prep("SELECT rootpage FROM sqlite_master WHERE name='tracks_added'");
        CHECK(s.step());
        page = s.i64(0);
    }
    auto good = names(fx.backups);
    std::string s = slurp(fx.path);
    s.replace(size_t(page - 1) * 4096, 4096, std::string(4096, '\xde'));
    write(fx.path, s);
    {
        Db db;
        CHECK(db.open(fx.path, false) && lists(db) == 1);
        for (int i = 0; i < 4; ++i) { ::usleep(2000); CHECK(!backup_library_db(db, fx.backups, "test")); }
    }
    CHECK(names(fx.backups) == good);
    Db db;
    CHECK(fx.open(db) && fx.rep.outcome == "restored_backup" && lists(db) == 1);
}

// One page of the file is overwritten: the root page of this table or index.
static void hurt(const std::string& path, const std::string& name) {
    int64_t page = 0;
    { Db b; CHECK(b.open_backup(path)); Stmt s = b.prep("SELECT rootpage FROM sqlite_master WHERE name=?1"); s.bind(1, name); CHECK(s.step()); page = s.i64(0); }
    std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary);
    f.seekp((page - 1) * 4096);
    f << std::string(4096, '\xde');
}

// Damaged while the Core runs. The next start puts the file aside and takes a backup, so nothing may be called saved from the
// moment the damage is known, and the person must be told.
static void damaged_while_running() {
    for (const char* found_by : {"a statement", "a backup", "a look after an edit"}) {
        Fx fx;
        std::mutex mu;
        { Db db; CHECK(fx.open(db)); add_songs(db, 300); add_list(db, "a"); fx.backup(db); db.exec("PRAGMA wal_checkpoint(TRUNCATE)"); }
        const std::string sound = slurp(fx.path);
        hurt(fx.path, "tracks_added");
        Db db;
        CHECK(db.open(fx.path, false));   // no check: it was sound when the Core started
        configure_connection(db);
        Library lib(db, mu);
        std::string code, by = found_by;
        CHECK(!db.in_doubt() && !db.damaged());
        if (by == "a statement") { Stmt s = db.prep("SELECT count(*) FROM tracks INDEXED BY tracks_added WHERE added_at>=0"); s.step(); CHECK(!s.ok()); }
        else if (by == "a backup") { ::usleep(2000); CHECK(!backup_library_db(db, fx.backups, "test")); }
        else CHECK(lib.playlist_mutate("a", "add", song_id(1), -1, code) && lib.edits() == 1);   // nobody knows it yet
        CHECK(db.wants_look() == (by != "a look after an edit") && !db.damaged());
        if (by != "a look after an edit") CHECK(!lib.playlist_mutate("a", "add", song_id(2), -1, code) && code == "busy");
        std::atomic<bool> stop{true};
        CHECK(db.look(fx.path) == DbCheck::Damaged && db.damaged() && !db.wants_look());
        const auto before = songs(db, "a");
        const int64_t n = lib.edits();
        CHECK(!lib.playlist_mutate("a", "add", song_id(3), -1, code) && code == "busy" && songs(db, "a") == before && lib.edits() == n + 1);
        code.clear();
        CHECK(!lib.playlist_create("new", code) && code == "busy" && lists(db) == 1);
        CHECK(db.damaged());
        // It was not the file (the disk did not deliver it once): edits are saved again.
        db.close();
        for (const char* s : {"-wal", "-shm"}) ::unlink((fx.path + s).c_str());
        write(fx.path, sound);
        CHECK(db.open(fx.path, false) && db.damaged());
        CHECK(db.look(fx.path, &stop) != DbCheck::Ok && db.damaged());   // the Core stops: no verdict
        stop = false;
        CHECK(db.look(fx.path, &stop) == DbCheck::Ok && !db.in_doubt());
        CHECK(lib.playlist_mutate("a", "add", song_id(3), -1, code) && songs(db, "a").size() == 1);
    }
}

// library.db is gone and its backups are there: it starts empty, and what is in these backups stays in them.
static void missing_with_backups() {
    Fx fx;
    auto best = [&] { int64_t n = 0; for (auto& f : names(fx.backups)) n = std::max(n, lists_in(fx.backups + "/" + f)); return n; };
    auto gone = [&] { for (const char* s : {"", "-wal", "-shm"}) ::unlink((fx.path + s).c_str()); };
    { Db db; CHECK(fx.open(db) && fx.rep.kept_backups.empty()); for (int i = 0; i < 20; ++i) add_list(db, "l" + std::to_string(i)); for (int i = 0; i < 3; ++i) fx.backup(db); }
    const auto old = names(fx.backups);
    gone();
    {
        Db db;
        CHECK(fx.open(db) && fx.rep.outcome == "created" && lists(db) == 0 && fx.rep.kept_backups == old);
        add_list(db, "new");
        for (int i = 0; i < 6; ++i) fx.backup(db);
        CHECK(best() == 20 && names(fx.backups).size() == 6);
    }
    { Db db; CHECK(fx.open(db) && fx.rep.outcome == "ok" && fx.rep.kept_backups == old); fx.backup(db); CHECK(best() == 20); }   // still so after a restart
    // Damaged later: the newest backup, and the older ones stay.
    fx.damage();
    { Db db; CHECK(fx.open(db) && fx.rep.outcome == "restored_backup" && lists(db) == 1 && fx.rep.kept_backups == old); for (int i = 0; i < 4; ++i) fx.backup(db); CHECK(best() == 20); }
    // Once more: all that is there now is kept.
    const auto all = names(fx.backups);
    gone();
    { Db db; CHECK(fx.open(db) && fx.rep.kept_backups == all); add_list(db, "x"); for (int i = 0; i < 4; ++i) fx.backup(db); CHECK(names(fx.backups).size() == all.size() + 3); }
    // The person puts an old one back: an ordinary library again.
    gone();
    write(fx.path, slurp(fx.backups + "/" + old[2]));
    { Db db; CHECK(fx.open(db) && lists(db) == 20 && fx.rep.kept_backups.empty()); for (int i = 0; i < 4; ++i) fx.backup(db); CHECK(names(fx.backups).size() == 3); }
    // Deleted by the person: nothing to tell any more.
    gone();
    { Db db; CHECK(fx.open(db) && fx.rep.kept_backups.size() == 3); }
    std::system(("rm -rf '" + fx.backups + "'").c_str());
    { Db db; CHECK(fx.open(db) && fx.rep.kept_backups.empty()); }
}

#ifdef __linux__
static int g_syncs = 0;   // of the -wal
extern "C" int fdatasync(int fd) {
    char p[4096], l[64];
    std::snprintf(l, sizeof l, "/proc/self/fd/%d", fd);
    ssize_t n = ::readlink(l, p, sizeof p);
    if (n > 4 && std::string(p, size_t(n)).compare(size_t(n) - 4, 4, "-wal") == 0) ++g_syncs;
    return int(::syscall(SYS_fdatasync, fd));
}
#endif
// "ok" for a playlist: it is on the disk, not only with the kernel. A scan does not wait for the disk.
static void on_the_disk() {
#ifdef __linux__
    Fx fx;
    Db db;
    std::mutex mu;
    CHECK(fx.open(db));
    add_songs(db, 10);
    Library lib(db, mu);
    std::string code;
    auto syncs = [](const std::function<void()>& f) { g_syncs = 0; f(); return g_syncs; };
    std::optional<std::string> p;
    CHECK(syncs([&] { p = lib.playlist_create("L", code); }) >= 1 && p);
    if (!p) return;
    CHECK(syncs([&] { CHECK(lib.playlist_mutate(*p, "add", song_id(1), -1, code)); }) >= 1);
    CHECK(syncs([&] { db.begin(); db.exec("UPDATE tracks SET scan_gen=scan_gen+1"); db.commit(); }) == 0);
    CHECK(syncs([&] { CHECK(!lib.playlist_mutate(*p, "remove", song_id(2), 0, code)); }) == 0);
    sqlite3_commit_hook(db.raw(), [](void*) { return 1; }, nullptr);
    CHECK(!lib.playlist_mutate(*p, "add", song_id(1), -1, code));
    sqlite3_commit_hook(db.raw(), nullptr, nullptr);
    CHECK(syncs([&] { db.exec("UPDATE tracks SET scan_gen=scan_gen+1"); }) == 0);   // also after one that was refused
#endif
}

// `edit <config folder> <seed>`: the editing half of db_keep.py. Says what it is about to save, then "ok" or "no".
static int edit_main(const std::string& dir, unsigned seed) {
    LibraryOpenReport rep;
    Db db;
    std::mutex mu;
    if (!open_library_db(db, dir + "/library.db", dir + "/backups", rep)) return 3;
    db.exec("PRAGMA wal_autocheckpoint=8");   // often, so that the -wal is written back in between
    std::vector<std::string> ids, all;
    { Stmt s = db.prep("SELECT track_id FROM tracks ORDER BY track_id"); while (s.step()) all.push_back(s.text(0)); }
    std::string pid;
    { Stmt s = db.prep("SELECT playlist_id FROM playlists ORDER BY name LIMIT 1"); if (s.step()) pid = s.text(0); }
    ids = songs(db, pid);
    Library lib(db, mu);
    auto say = [](const char* w, const std::vector<std::string>& v) {
        std::printf("%s", w);
        for (auto& x : v) std::printf(" %s", x.c_str());
        std::printf("\n");
        std::fflush(stdout);
    };
    say("at", ids);
    std::srand(seed);
    for (int i = 0; i < 40; ++i) {
        auto next = ids;
        std::string code, t = all[size_t(std::rand()) % all.size()];
        size_t pos = size_t(std::rand()) % ids.size();
        const char* op = i % 4 == 3 ? "remove" : i % 4 == 2 ? "move" : "add";
        if (op[0] == 'a') next.insert(next.begin() + long(pos), t);
        else if (op[0] == 'r') { t = ids[pos]; next.erase(next.begin() + long(pos)); }
        else { t = ids[pos]; auto it = std::find(next.begin(), next.end(), t); next.erase(it); next.insert(next.begin() + long(pos), t); }
        say("try", next);
        bool ok = lib.playlist_mutate(pid, op, t, int64_t(pos), code);
        std::printf("%s\n", ok ? "ok" : "no");
        std::fflush(stdout);
        if (ok) ids = next;
        if (i == 20) backup_library_db(db, dir + "/backups", "periodic");
    }
    db.exec("PRAGMA wal_checkpoint(TRUNCATE)");
    return 0;
}

int main(int argc, char** argv) {
    if (argc > 3 && std::string(argv[1]) == "edit") return edit_main(argv[2], unsigned(std::atoi(argv[3])));
    rotation();
    put_aside();
    backup_unknown();
    not_damaged();
    edits();
    backup_of_damaged();
    damaged_while_running();
    missing_with_backups();
    on_the_disk();
    std::printf("library_db: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
