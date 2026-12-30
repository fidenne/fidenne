#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# library.db is never given up: not on a full disk, not after a power cut, not when it cannot be read, and a damaged one
# stays next to the new one. Runs the real daemon again and again on made-up files. Not as root (permissions are tested).
# Usage: db_keep.py <build dir> <empty folder on a file system of its own, 6 to 16 MB> [case ...]
#   docker run --user ... --tmpfs /small:size=8m,mode=1777 ... python3 tests/recovery/db_keep.py <build> /small
import glob, hashlib, json, os, random, re, shutil, signal, socket, sqlite3, struct, subprocess, sys, tempfile, time

BUILD, SMALL = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
CASES = sys.argv[3:] or ["fill", "full", "kill", "edit", "eio", "damage", "locked", "access", "settings"]
HERE = os.path.dirname(os.path.abspath(__file__))
WORK = tempfile.mkdtemp(prefix="fidenne-dbkeep.")
MUSIC, C, MARK = WORK + "/music", SMALL + "/config", WORK + "/mark"
SONGS, LISTS = 12, {"List 0": 12, "List 1": 12, "List 2": 12}
passed = failed = starts = 0
bad = {}


def check(ok, what, detail=""):
    global passed, failed
    if ok:
        passed += 1
    else:
        failed += 1
        key = re.sub(r" at call \d+", "", what)
        bad[key] = bad.get(key, 0) + 1
        if bad[key] <= 2:
            print("   BAD  %s%s" % (what, "  [%s]" % detail[-160:].strip().replace("\n", " / ") if detail else ""), flush=True)
    return ok


def wav(path, seed):
    data, title = random.Random(seed).randbytes(4410), b"Song %02d\0" % seed
    info = b"INFOINAM" + struct.pack("<I", len(title)) + title
    body = b"WAVEfmt " + struct.pack("<IHHIIHH", 16, 1, 2, 44100, 176400, 4, 16) + b"LIST" + struct.pack("<I", len(info)) + info
    body += b"data" + struct.pack("<I", len(data)) + data
    open(path, "wb").write(b"RIFF" + struct.pack("<I", len(body)) + body)


def ask(cfg, cmd="status"):
    try:
        with socket.socket(socket.AF_UNIX) as s:
            s.settimeout(10)
            s.connect(cfg + "/run/admin.sock")
            s.sendall(json.dumps({"cmd": cmd}).encode() + b"\n")
            with s.makefile() as f:
                return json.loads(f.readline())
    except (OSError, ValueError):
        return None


class Run:
    """One start of the daemon: `up` with its status, or `code` when it ended by itself."""

    def __init__(self, cfg, wait=15.0, scanned=False, **env):
        global starts
        starts += 1
        e = dict(os.environ, FIDENNE_CONFIG_DIR=cfg, FIDENNE_MUSIC_ROOTS=MUSIC, FIDENNE_SERVE_ENABLED="false", FIDENNE_LOG_STDERR="true", **env)
        self.err = tempfile.TemporaryFile()
        self.p = subprocess.Popen([BUILD + "/fidenne-cored"], env=e, stdout=subprocess.DEVNULL, stderr=self.err)
        self.status, end = None, time.time() + wait
        while time.time() < end and self.p.poll() is None:
            self.status = ask(cfg)
            if self.status and (not scanned or self.status["library"]["tracks"]["online"] == SONGS):
                break
            time.sleep(0.01)
        self.up = self.p.poll() is None and self.status is not None

    def stop(self):
        if self.p.poll() is None:
            self.p.send_signal(signal.SIGTERM)
            try:
                self.p.wait(15)
            except subprocess.TimeoutExpired:
                self.p.kill()
                self.p.wait()
        self.code = self.p.returncode
        self.err.seek(0)
        self.text = self.err.read().decode(errors="replace")
        return self


def lists(db, immutable=False):
    """Playlists with their number of songs. Works on a copy, so nothing is changed by looking."""
    d = tempfile.mkdtemp(dir=WORK)
    try:
        for s in ("",) if immutable else ("", "-wal"):
            if os.path.exists(db + s):
                shutil.copy(db + s, d + "/x.db" + s)
        os.chmod(d + "/x.db", 0o600)
        c = sqlite3.connect(d + "/x.db")
        r = dict(c.execute("select name, (select count(*) from playlist_items i where i.playlist_id=p.playlist_id) from playlists p"))
        c.close()
        return r
    except (sqlite3.Error, OSError) as e:
        return {"unreadable": str(e)[:50]}
    finally:
        shutil.rmtree(d)


def version_of(db):
    d = tempfile.mkdtemp(dir=WORK)
    try:
        for s in ("", "-wal"):
            if os.path.exists(db + s):
                shutil.copy(db + s, d + "/x.db" + s)
        c = sqlite3.connect(d + "/x.db")
        r = c.execute("select v from schema_meta where k='schema_version'").fetchone()[0]
        c.close()
        return r
    except (sqlite3.Error, OSError) as e:
        return str(e)[:50]
    finally:
        shutil.rmtree(d)


def digest(p):
    return hashlib.sha256(open(p, "rb").read()).hexdigest()[:16] if os.path.exists(p) else None


def files(cfg):
    """Everything that is not a log, a socket or the shared memory of SQLite."""
    r = {}
    for d, _, fs in os.walk(cfg):
        for f in fs:
            p = d + "/" + f
            if "/logs" in d or "/run" in d or f.endswith("-shm") or f.startswith("auth.db") or f == "fill":
                continue
            try:
                r[os.path.relpath(p, cfg)] = digest(p)
            except PermissionError:
                r[os.path.relpath(p, cfg)] = "no access"
    return {k: v for k, v in r.items() if v != digest("/dev/null")}


def put(src):
    for p in glob.glob(SMALL + "/*") + glob.glob(SMALL + "/.*"):
        if os.path.isdir(p):
            subprocess.run(["chmod", "-R", "u+rwx", p])
            shutil.rmtree(p)
        else:
            os.unlink(p)
    shutil.copytree(src, C)
    if os.path.exists(MARK):
        os.unlink(MARK)


def fill(free_kb):
    s = os.statvfs(SMALL)
    n = s.f_bavail * s.f_frsize - free_kb * 1024
    with open(SMALL + "/fill", "wb", buffering=0) as f:
        try:
            while n > 0:
                n -= f.write(b"x" * min(n, 65536))
        except OSError:
            pass


def aside(cfg):
    return sorted(p for p in glob.glob(cfg + "/library.db.broken*") if not p.endswith(("-wal", "-shm")))


def templates():
    """clean: everything in library.db. wal: the playlists only in the -wal, as after a power cut. mix: one more list there."""
    os.makedirs(MUSIC)
    for i in range(SONGS):
        wav("%s/s%02d.wav" % (MUSIC, i), i)
    base = WORK + "/base"
    r = Run(base, 30, scanned=True).stop()
    assert r.up, r.text[-800:]
    out = {}
    for name in ("clean", "wal", "mix"):
        d = WORK + "/t-" + name
        shutil.copytree(base, d, ignore=shutil.ignore_patterns("admin.sock", "*-shm", "logs", "art"))
        c = sqlite3.connect(d + "/library.db")
        c.execute("pragma journal_mode=wal")
        c.execute("pragma wal_autocheckpoint=0")
        ids = [x[0] for x in c.execute("select track_id from tracks order by title")]

        def add(k):
            c.execute("insert into playlists values(?,?,1,1)", ("p%d" % k, "List %d" % k))
            c.executemany("insert into playlist_items values(?,?,?)", [("p%d" % k, i, t) for i, t in enumerate(ids)])
            c.commit()
        for k in range(2 if name == "mix" else 3):
            add(k)
        if name != "wal":
            c.execute("pragma wal_checkpoint(truncate)")
        if name == "mix":
            add(2)
        out[name] = d + "-done"
        shutil.copytree(d, d + "-done", ignore=shutil.ignore_patterns("*-shm") if name != "clean" else shutil.ignore_patterns("*-shm", "*-wal"))
        c.close()
        assert lists(d + "-done/library.db") == LISTS, name
    version = sqlite3.connect(base + "/library.db").execute("select v from schema_meta where k='schema_version'").fetchone()[0]
    if version == "2":   # the file of 0.1.x: this build has to update it
        for name in ("clean", "wal"):
            d = WORK + "/t-v1" + name
            shutil.copytree(out[name], d)
            c = sqlite3.connect(d + "/library.db")
            c.execute("pragma wal_autocheckpoint=0")
            for q in ("drop index tracks_fp", "drop index tracks_nofp", "drop index playlist_items_track", "alter table tracks drop column content_fp",
                      "alter table tracks drop column missing_since", "update schema_meta set v='1' where k='schema_version'"):
                c.execute(q)
            c.commit()
            if name == "clean":
                c.execute("pragma wal_checkpoint(truncate)")
            shutil.copytree(d, d + "-done", ignore=shutil.ignore_patterns("*-shm") if name == "wal" else shutil.ignore_patterns("*-shm", "*-wal"))
            c.close()
            out["v1" + name] = d + "-done"
            assert lists(d + "-done/library.db") == LISTS, "v1" + name
    else:
        print("   NOT_RUN: this build has no older library.db to update")
    return out


def with_backup(src, n=1):
    """A copy of src with n good backups in backups/."""
    d = "%s-backup%d" % (src, n)
    if not os.path.exists(d):
        shutil.copytree(src, d)
        os.makedirs(d + "/backups", exist_ok=True)
        for i in range(n):
            s, b = sqlite3.connect(d + "/library.db"), sqlite3.connect("%s/backups/library-%013d.db" % (d, 1760000000000 + i))
            s.backup(b)
            b.close()
            s.close()
        for x in ("-wal", "-shm"):
            if os.path.exists(src + "/library.db" + x):
                shutil.copy(src + "/library.db" + x, d + "/library.db" + x)
            elif os.path.exists(d + "/library.db" + x):
                os.unlink(d + "/library.db" + x)
    return d


def damage(cfg, how):
    p = cfg + "/library.db"
    n = os.path.getsize(p)
    with open(p, "r+b") as f:
        if how == "header":
            f.write(b"not a database at all" * 8)
        elif how == "pages":
            for off in range(8192, n, 4096 * 2):
                f.seek(off)
                f.write(b"\xde\xad\xbe\xef" * 256)
        elif how == "cut":
            f.truncate(n // 2 + 100)
        elif how == "zero":
            f.write(b"\0" * n)
        elif how == "empty":
            f.truncate(0)


def good(what, detail, old=None):
    """After a normal start: the library has all lists and nothing was put aside."""
    r = Run(C).stop()
    check(r.up, what + ": starts again", detail + " exit %s %s" % (r.code, "" if r.up else r.text))
    got = lists(C + "/library.db")
    check(got == LISTS, what + ": all playlists are there", "%s: %s" % (detail, got))
    check(not aside(C), what + ": nothing was taken for damaged", detail)


T = templates()
print("templates: %s" % ", ".join(T))

if "fill" in CASES:
    print("== a full disk, ten starts in a row")
    sizes = list(range(0, 300, 8)) + [320, 384, 448, 512, 640, 768, 1024, 1536]
    for name, src in T.items():
        ran = set()
        for free in sizes:
            put(src)
            fill(free)
            codes = []
            for _ in range(10):
                before = files(C)
                r = Run(C).stop()
                codes.append(r.code if not r.up else 0)
                if r.up:
                    break
                if r.code == 3:
                    # Only new files (a backup that was finished) may have come; nothing that was there has changed.
                    after = files(C)
                    # An update that did not fit is taken back; closing may then write the -wal into library.db: other bytes, same content.
                    same = all(after.get(k) == v for k, v in before.items())
                    back = "did not finish" in r.text and lists(C + "/library.db") == LISTS and version_of(C + "/library.db") == "1"
                    check(same or back, "full disk: exit 3 changes nothing", "%s %d KB" % (name, free))
                    check("library.db" in r.text and "nothing was changed" in r.text.lower(), "full disk: the message says so", r.text[-200:])
            check(set(codes) <= {0, 2, 3}, "full disk: known exits", "%s %d KB %s" % (name, free, codes))
            ran |= set(codes)
            os.unlink(SMALL + "/fill")
            good("full disk", "%s %d KB exits %s" % (name, free, codes))
        print("   %-8s %d sizes, exits seen %s" % (name, len(sizes), sorted(ran)), flush=True)
    first = WORK + "/t-first"   # the very first start of the library on a full disk
    os.makedirs(first)
    shutil.copy(T["clean"] + "/auth.db", first)
    for free in range(0, 300, 8):
        put(first)
        fill(free)
        for _ in range(10):
            if Run(C).stop().up:
                break
        os.unlink(SMALL + "/fill")
        r = Run(C).stop()   # no songs are read here: a file system this small counts as nearly full
        check(r.up and not aside(C) and r.status["db"]["library"] in ("created", "ok"), "first start on a full disk: goes on later", "%d KB %s" % (free, r.code))

if {"full", "kill", "eio", "edit"} & {c.split("-")[0] for c in CASES}:
    shim = WORK + "/faults.so"
    subprocess.run(["cc", "-shared", "-fPIC", "-O1", "-w", "-o", shim, HERE + "/db_faults.c", "-ldl", "-lpthread"], check=True)


def faults(mode, name, src, prepare, after, most=400):
    n = 0
    while n < most:
        n += 1
        put(src)
        prepare and prepare()
        was = {s: digest(C + "/library.db" + s) for s in ("", "-wal")}
        for turn in range(3 if mode == "full" else 1):
            r = Run(C, LD_PRELOAD=shim, FAULT_DIR=C, FAULT_MODE=mode, FAULT_AT=str(n), FAULT_MARK=MARK)
            r.stop()
            if r.up:
                break
        if not os.path.exists(MARK):
            break
        after("%s at call %d" % (mode, n), "%s exit %s" % (name, r.code), was)
    print("   %-24s %s at %d places" % (name, mode, n - 1), flush=True)


def after_damage(what, detail, was):
    """A damaged library: the backup is in its place, or a new one, and the old file is still there with its -wal."""
    for turn in range(2):
        r = Run(C).stop()
        check(r.up, what + ": starts again", detail)
        a = aside(C)
        hit = [p for p in a if digest(p) == was[""]]
        check(len(hit) >= 1, what + ": the damaged file is kept", "%s: %s" % (detail, [os.path.basename(x) for x in glob.glob(C + "/library.db*")]))
        if was["-wal"] and was["-wal"] != digest("/dev/null"):
            check(was["-wal"] in [digest(p + "-wal") for p in a], what + ": with its -wal", detail)
        said = (r.status or {}).get("db", {}).get("library_put_aside") or []
        check(sorted(said) == [os.path.basename(p) for p in a] and said, what + ": the status says so", "%s: %s" % (detail, said))
        if glob.glob(C + "/backups/library-*.db"):
            check(lists(C + "/library.db") == LISTS, what + ": the backup is in its place", "%s: %s" % (detail, lists(C + "/library.db")))
        check(not glob.glob(C + "/library.db.restore*"), what + ": no leftover", detail)


if "full" in CASES or "kill" in CASES:
    for mode in ("full", "kill"):
        if mode not in CASES:
            continue
        print("== %s at every step" % {"full": "the disk fills up", "kill": "a power cut"}[mode])
        for name in T:
            faults(mode, name, T[name], None, lambda w, d, was: good(w, d))
        faults(mode, "damaged, backup", with_backup(T["mix"]), lambda: damage(C, "pages"), after_damage)
        faults(mode, "damaged, no backup", T["mix"], lambda: damage(C, "pages"), after_damage)

def songs_of(db, name="List 0"):
    d = tempfile.mkdtemp(dir=WORK)
    try:
        for s in ("", "-wal"):
            if os.path.exists(db + s):
                shutil.copy(db + s, d + "/x.db" + s)
        c = sqlite3.connect(d + "/x.db")
        r = [x[0] for x in c.execute("select track_id from playlist_items i join playlists p using(playlist_id) where p.name=? order by position", (name,))]
        c.close()
        return r
    except (sqlite3.Error, OSError) as e:
        return ["unreadable", str(e)[:50]]
    finally:
        shutil.rmtree(d)


def edit(what, detail, seed, **env):
    """40 changes to List 0. What was called saved is there afterwards, what was refused is not, the last one may be either."""
    old = songs_of(C + "/library.db")
    p = subprocess.run([BUILD + "/fidenne-library-db-tests", "edit", C, str(seed)], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, env=dict(os.environ, **env))
    now, open_, saved, refused = old, None, 0, 0
    for line in p.stdout.decode().splitlines():
        w = line.split()
        if w[0] == "at":
            check(w[1:] == old, what + ": it begins with the list as it was", detail)
        elif w[0] == "try":
            open_ = w[1:]
        elif w[0] == "ok":
            now, open_, saved = open_, None, saved + 1
        elif w[0] == "no":
            open_, refused = None, refused + 1
    ok = [now] + ([open_] if open_ is not None else [])
    detail += " exit %s, %d saved, %d refused" % (p.returncode, saved, refused)
    got = songs_of(C + "/library.db")
    check(got in ok, what + ": the list is what was said", "%s: %d songs, expected %s" % (detail, len(got), [len(x) for x in ok]))
    if os.path.exists(SMALL + "/fill"):
        os.unlink(SMALL + "/fill")
    r = Run(C).stop()
    check(r.up and not aside(C), what + ": starts again", detail)
    check(songs_of(C + "/library.db") == got, what + ": the start changes nothing", detail)
    rest = lists(C + "/library.db")
    check({k: v for k, v in rest.items() if k != "List 0"} == {"List 1": 12, "List 2": 12}, what + ": the other lists are there", "%s: %s" % (detail, rest))
    return saved, refused


EDIT = [c[5:] for c in CASES if c.startswith("edit-")] or (["clean", "wal", "mix"] if "edit" in CASES else [])   # edit-wal: only this one
if EDIT:
    print("== changes to a playlist while the disk is full, fills up or the power goes")
    for name in EDIT:
        n, sums = 0, [0, 0]
        for free in range(0, 700, 4):
            put(T[name])
            fill(free)
            a = edit("changes on a full disk", "%s %d KB" % (name, free), n)
            sums, n = [sums[0] + a[0], sums[1] + a[1]], n + 1
        print("   %-8s %d sizes: %d saved, %d refused" % (name, n, *sums), flush=True)
        check(sums[1] > 0, "changes on a full disk: some were refused", name)
        for mode in ("full", "kill"):
            n, sums = 0, [0, 0]
            while n < 900:
                n += 1
                put(T[name])
                a = edit("changes, " + mode, "%s at call %d" % (name, n), 7, LD_PRELOAD=shim, FAULT_DIR=C, FAULT_MODE=mode, FAULT_AT=str(n), FAULT_MARK=MARK)
                sums = [sums[0] + a[0], sums[1] + a[1]]
                if not os.path.exists(MARK):
                    break
            print("   %-8s %s at %d places: %d saved, %d refused" % (name, mode, n - 1, *sums), flush=True)

if "eio" in CASES:
    print("== the disk cannot be read")
    for name in T:
        def readable_again(what, detail, was):
            check(digest(C + "/library.db") == was[""], what + ": library.db is untouched", detail) if "exit 3" in detail else None
            good(what, detail)
        faults("eio", name, T[name], None, readable_again, most=60)

if "damage" in CASES:
    print("== damaged files")
    for how in ("header", "pages", "cut", "zero", "empty"):
        for b in (True, False):
            src = with_backup(T["mix"], 3) if b else T["mix"]
            put(src)
            damage(C, how)
            first = {s: digest(C + "/library.db" + s) for s in ("", "-wal")}
            label = "%s, %s" % (how, "backup" if b else "no backup")
            for _ in range(10):
                Run(C).stop()
            check(len(aside(C)) == 1, "ten starts after damage: one file put aside", "%s: %s" % (label, [os.path.basename(x) for x in aside(C)]))
            after_damage("damaged", label, first)
            if b:
                check(len(glob.glob(C + "/backups/library-*.db")) >= 3, "damaged: the backups are still there", label)
            # Damaged again: the first one stays.
            damage(C, "pages")
            second = {s: digest(C + "/library.db" + s) for s in ("", "-wal")}
            after_damage("damaged twice", label, second)
            check(first[""] in [digest(p) for p in aside(C)], "damaged twice: the first one is still there", label)
    # The disk is full at that moment: nothing happens until there is space.
    put(with_backup(T["mix"], 1))
    damage(C, "pages")
    first = {s: digest(C + "/library.db" + s) for s in ("", "-wal")}
    fill(24)
    codes = [Run(C).stop().code for _ in range(10)]
    check(digest(C + "/library.db") == first[""] and digest(C + "/library.db-wal") == first["-wal"] and set(codes) <= {2, 3},
          "damaged on a full disk: nothing is touched", str(codes))
    os.unlink(SMALL + "/fill")
    after_damage("damaged on a full disk", "later", first)
    print("   five kinds of damage, with and without a backup, twice")

if "locked" in CASES:
    print("== another program holds library.db")
    put(T["clean"])
    k = sqlite3.connect(C + "/library.db", isolation_level=None)
    k.execute("pragma locking_mode=exclusive")
    k.execute("begin exclusive")
    r = Run(C, 20).stop()
    check(r.code == 3 and not aside(C), "locked: exit 3 and nothing is put aside", "exit %s %s" % (r.code, aside(C)))
    k.execute("rollback")
    k.close()
    good("locked", "later")

if "access" in CASES:
    print("== no permission")
    if os.getuid() == 0:
        print("   NOT_RUN: root may do everything")
    else:
        for what, target, mode in (("library.db unreadable", "library.db", 0), ("library.db read-only", "library.db", 0o400), ("config folder read-only", ".", 0o500)):
            for name in T:
                put(T[name])
                before = files(C)
                old = os.stat(C + "/" + target).st_mode & 0o777
                os.chmod(C + "/" + target, mode)
                r = Run(C).stop()
                os.chmod(C + "/" + target, old)
                check(not r.up and r.code in (2, 3), what + ": does not start", "%s exit %s" % (name, r.code))
                check({k: v for k, v in files(C).items() if k in before} == before, what + ": nothing changed", "%s: %s" % (name, sorted(files(C))))
                good(what, name)
        if "v1clean" in T:
            for name in ("v1clean", "v1wal"):
                put(T[name])
                os.makedirs(C + "/backups", exist_ok=True)
                os.chmod(C + "/backups", 0o500)
                was = digest(C + "/library.db")
                r = Run(C).stop()
                os.chmod(C + "/backups", 0o700)
                check(not r.up and r.code in (2, 3) and digest(C + "/library.db") == was, "no backup, no update", "%s exit %s" % (name, r.code))
                good("no backup, no update", name)

put(T["clean"])
if "settings" in CASES and "settings_effective" not in Run(C).stop().text:
    print("== settings.json\n   NOT_RUN: this version has none")
elif "settings" in CASES and os.getuid() != 0:
    print("== settings.json")
    put(T["clean"])
    s = C + "/settings.json"
    open(s, "w").write('{"version":1,"name":"Mine","max_streams":3}')
    was = digest(s)
    os.chmod(s, 0)
    r = Run(C).stop()
    names = os.listdir(C)
    os.path.exists(s) and os.chmod(s, 0o600)
    check(not r.up and r.code == 3 and digest(s) == was and "settings.json.bad" not in names, "settings.json unreadable: stops and keeps it", "exit %s %s" % (r.code, names))
    for i in range(3):
        open(s, "w").write("broken %d" % i)
        Run(C).stop()
    kept = sorted(open(p).read() for p in glob.glob(s + ".bad*"))
    check(kept == ["broken 0", "broken 1", "broken 2"], "every damaged settings.json is kept", str(kept))

shutil.rmtree(WORK, ignore_errors=True)
for k, n in bad.items():
    print("   BAD x %d: %s" % (n, k))
print("RESULT: %d passed, %d failed, %d starts" % (passed, failed, starts))
sys.exit(failed != 0)
