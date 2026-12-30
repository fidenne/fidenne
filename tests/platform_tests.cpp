// SPDX-License-Identifier: Apache-2.0
// Platform layer tests (C-08): the same checks on POSIX and Windows.
// The binary is also its own child process: `--child <mode>` (see child_main).
#include "net/iface.hpp"
#include "platform/fspath.hpp"
#include "platform/ifaces.hpp"
#include "platform/network_categories.hpp"
#include "platform/ipc.hpp"
#include "platform/power.hpp"
#include "platform/proc.hpp"
#include "platform/signal.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <set>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/resource.h>
#include <unistd.h>
#endif

using namespace fidenne;
using namespace fidenne::platform;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

static int64_t my_pid() {
#if defined(_WIN32)
    return int64_t(GetCurrentProcessId());
#else
    return int64_t(::getpid());
#endif
}

static void sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// ---------------- framing shared with the child (u32 BE length + bytes, as the scan worker) ----------------
static bool child_read(void* p, size_t n) { return std::fread(p, 1, n, stdin) == n; }
static bool child_write(const void* p, size_t n) { return std::fwrite(p, 1, n, stdout) == n; }
static bool child_read_frame(std::string& s) {
    uint8_t b[4];
    if (!child_read(b, 4)) return false;
    uint32_t n = uint32_t(b[0]) << 24 | uint32_t(b[1]) << 16 | uint32_t(b[2]) << 8 | b[3];
    s.assign(n, '\0');
    return n == 0 || child_read(s.data(), n);
}
static bool child_write_frame(const std::string& s) {
    uint32_t n = uint32_t(s.size());
    uint8_t b[4] = {uint8_t(n >> 24), uint8_t(n >> 16), uint8_t(n >> 8), uint8_t(n)};
    bool ok = child_write(b, 4) && child_write(s.data(), s.size());
    std::fflush(stdout);
    return ok;
}
static bool send_frame(Process& p, const std::string& s) {
    uint32_t n = uint32_t(s.size());
    uint8_t b[4] = {uint8_t(n >> 24), uint8_t(n >> 16), uint8_t(n >> 8), uint8_t(n)};
    return p.write_all(b, 4) && p.write_all(s.data(), s.size());
}
static IoResult recv_frame(Process& p, std::string& s, int timeout_ms) {
    int64_t deadline = mono_now_ms() + timeout_ms;
    uint8_t b[4];
    IoResult r = p.read_exact(b, 4, deadline);
    if (r != IoResult::Ok) return r;
    uint32_t n = uint32_t(b[0]) << 24 | uint32_t(b[1]) << 16 | uint32_t(b[2]) << 8 | b[3];
    if (n > (64u << 20)) return IoResult::Error;
    s.assign(n, '\0');
    return n ? p.read_exact(s.data(), n, deadline) : IoResult::Ok;
}

static int child_main(const std::vector<std::string>& args) {
    stdio_binary();
    const std::string mode = args.size() > 2 ? args[2] : "";
    if (mode == "args") {   // every argument after the mode, one frame each, then an empty end frame
        for (size_t i = 3; i < args.size(); ++i) child_write_frame("A" + args[i]);
        child_write_frame("");
        return 0;
    }
    if (mode == "echo") {
        std::string s;
        while (child_read_frame(s)) if (!child_write_frame(s)) return 2;
        return 0;
    }
    if (mode == "hang") { for (;;) sleep_ms(1000); }
    if (mode == "split") {   // half of a reply, the rest after the parent asks for it
        std::string s;
        child_write("ab", 2);
        std::fflush(stdout);
        child_read_frame(s);
        child_write("cd", 2);
        std::fflush(stdout);
        return 0;
    }
    if (mode == "crash") {   // an access violation, as a parser bug in the scan worker would be
        std::string s;
        child_read_frame(s);
        volatile int* np = nullptr;
        *np = 1;
        return 0;
    }
    if (mode == "exit") return args.size() > 3 ? std::atoi(args[3].c_str()) : 0;
    if (mode == "prio") {
#if defined(_WIN32)
        child_write_frame(GetPriorityClass(GetCurrentProcess()) == IDLE_PRIORITY_CLASS ? "idle" : "other");
#else
        errno = 0;
        int p = ::getpriority(PRIO_PROCESS, 0);
        child_write_frame(p == 19 ? "idle" : "other");
#endif
        return 0;
    }
    if (mode == "bg") {
        bool entered = enter_background_mode();
#if defined(_WIN32)
        entered = entered && GetPriorityClass(GetCurrentProcess()) == IDLE_PRIORITY_CLASS;
#endif
        child_write_frame(entered ? "1" : "0");
        return 0;
    }
    if (mode == "spawn-hang") {   // starts a grandchild that dies with us, reports its pid, then waits
        SpawnOptions o;
        o.exe = self_exe_path();
        o.args = {"--child", "hang"};
        auto gc = Process::spawn(o);
        if (!gc) return 3;
        child_write_frame(std::to_string(gc->pid()));
        for (;;) sleep_ms(1000);
    }
    if (mode == "stopwait") {
        install_stop_handlers();
        child_write_frame("ready");
        bool stopped = wait_for_stop(15000);
        stop_finished();
        return stopped ? 0 : 3;
    }
#if defined(_WIN32)
    if (mode == "stop-parent") {
        install_stop_handlers();
        SpawnOptions o;
        o.exe = self_exe_path();
        o.args = {"--child", "hang"};
        auto p = Process::spawn(o);
        if (!p) return 4;
        bool watched = stop_with_parent(p->pid());
        child_write_frame(watched ? "1" : "0");
        if (!watched) return 5;
        p->kill();
        int code = 0;
        if (!p->wait(5000, &code)) return 6;
        bool stopped = wait_for_stop(2000);
        stop_finished();
        return stopped ? 0 : 3;
    }
#endif
    return 64;
}

static std::string base_dir() {
    static std::string b = temp_dir() + "/fid-plat-" + std::to_string(my_pid()) + "-" + std::to_string(mono_now_ms());
    return b;
}

static size_t tmp_files_in(const std::string& dir) {
    std::vector<DirEntry> es;
    list_dir(dir, es);
    size_t n = 0;
    for (auto& e : es) if (e.name.find(".tmp") != std::string::npos) ++n;
    return n;
}

static std::vector<std::string> g_cleanup_files, g_cleanup_dirs;

// Root and base confinement rules (core-wire): pure string checks, both styles on every build.
static void test_path_rules() {
    using fidenne::platform::PathStyle;
    const PathStyle P = PathStyle::Posix, W = PathStyle::Windows;
    // POSIX
    CHECK(is_absolute_path("/nas/music", P) && !is_absolute_path("nas/music", P) && !is_absolute_path("", P));
    CHECK(!is_absolute_path("C:\\Music", P));
    CHECK(!is_absolute_path(std::string("/a\0b", 4), P));
    CHECK(path_same_or_below("/nas/music", "/nas", P) && path_same_or_below("/nas", "/nas", P) && path_same_or_below("/nas/", "/nas", P));
    CHECK(path_same_or_below("/nas/music", "/nas/", P) && path_same_or_below("/anything", "/", P));
    CHECK(!path_same_or_below("/nasty", "/nas", P) && !path_same_or_below("/nas", "/nas/music", P));
    CHECK(!path_same_or_below("/NAS/music", "/nas", P));            // POSIX: case matters
    CHECK(!path_same_or_below("nas/music", "nas", P));              // relative: never confined
    // Windows: drive letters, both separators, case folding, extended and UNC forms
    CHECK(is_absolute_path("C:\\Users\\me\\Music", W) && is_absolute_path("c:/Users/me/Music", W) && is_absolute_path("D:\\", W));
    CHECK(!is_absolute_path("C:Music", W) && !is_absolute_path("Music\\x", W) && !is_absolute_path("/nas/music", W));
    CHECK(!is_absolute_path("\\\\server", W) && !is_absolute_path("\\\\server\\", W));
    CHECK(is_absolute_path("\\\\nas\\music", W) && is_absolute_path("//nas/music/jazz", W));
    CHECK(is_absolute_path("\\\\?\\C:\\Music", W) && is_absolute_path("\\\\?\\UNC\\nas\\music", W));
    CHECK(!is_absolute_path("\\\\?\\relative", W));
    CHECK(path_same_or_below("C:\\Users\\Me\\Music\\Jazz", "c:/users/me/music", W));
    CHECK(path_same_or_below("C:\\Users\\Me\\Music", "C:\\Users\\Me\\Music\\", W));
    CHECK(!path_same_or_below("C:\\Users\\Me\\Musical", "C:\\Users\\Me\\Music", W));
    CHECK(!path_same_or_below("D:\\Music", "C:\\Music", W));
    CHECK(path_same_or_below("E:\\Albums\\x", "E:\\", W) && path_same_or_below("E:\\", "e:/", W));
    CHECK(!path_same_or_below("F:\\Albums", "E:\\", W));
    CHECK(path_same_or_below("\\\\?\\C:\\Users\\Me\\Music\\a", "C:\\Users\\Me\\Music", W));   // extended spelling of the same path
    CHECK(path_same_or_below("\\\\NAS\\Music\\Jazz", "\\\\?\\UNC\\nas\\music", W));
    CHECK(!path_same_or_below("\\\\nas\\musicx", "\\\\nas\\music", W) && !path_same_or_below("\\\\other\\music", "\\\\nas\\music", W));
    CHECK(!path_same_or_below("C:\\Music\\x", "\\\\nas\\music", W));
    // Non-ASCII letters are compared exactly: a different case there is "not below" (fails closed).
    CHECK(path_same_or_below("C:\\음악\\재즈", "c:\\음악", W) && !path_same_or_below("C:\\Ä\\x", "C:\\ä", W));
    // core-wire review L2: a "." or ".." component in either path is never "below" (fails closed, both styles);
    // on Windows neither is a component that ends in a dot or a space (the OS strips them).
    CHECK(!path_same_or_below("/nas/../etc", "/nas", P) && !path_same_or_below("/nas/./x", "/nas", P));
    CHECK(!path_same_or_below("/nas/..", "/nas", P) && !path_same_or_below("/nas/x", "/nas/.", P) && !path_same_or_below("/x", "/nas/..", P));
    CHECK(path_same_or_below("/nas/..x/.y", "/nas", P) && path_same_or_below("/nas/a..", "/nas", P));   // only whole components
    CHECK(!path_same_or_below("C:\\Music\\..\\Windows", "C:\\Music", W) && !path_same_or_below("C:/Music/../Windows", "c:\\music", W));
    CHECK(!path_same_or_below("\\\\?\\C:\\Music\\..\\Win", "C:\\Music", W) && !path_same_or_below("\\\\nas\\music\\..\\other", "\\\\nas\\music", W));
    CHECK(!path_same_or_below("C:\\Music\\.\\x", "C:\\Music", W) && !path_same_or_below("C:\\Music\\x.", "C:\\Music", W));
    CHECK(!path_same_or_below("C:\\Music\\x \\y", "C:\\Music", W) && !path_same_or_below("C:\\Music\\x", "C:\\Music.", W));
    CHECK(path_same_or_below("C:\\Music\\a.b\\c", "C:\\Music", W) && path_same_or_below("C:\\Music\\.x", "C:\\Music", W));
    // The native style is the default.
#if defined(_WIN32)
    CHECK(is_absolute_path("C:\\x") && !is_absolute_path("/x"));
#else
    CHECK(is_absolute_path("/x") && !is_absolute_path("C:\\x"));
#endif
}

static void test_fspath() {
    std::string base = base_dir();
    CHECK(mkdirs(base, 0700));
    g_cleanup_dirs.push_back(base);
    CHECK(exists(base));
    auto bi = stat_path(base);
    CHECK(bi && bi->is_dir && !bi->is_regular);
    CHECK(private_to_user(base));

    // Korean + emoji names.
    std::string kdir = base + "/음악 폴더/가수 🎤";
    CHECK(mkdirs(kdir, 0700));
    g_cleanup_dirs.push_back(base + "/음악 폴더");
    g_cleanup_dirs.push_back(kdir);
    std::string kfile = kdir + "/노래 🎵 😀.flac";
    std::string payload = "fLaC 데이터 \x01\x02\x00\xff end";
    payload.push_back('\0');
    CHECK(write_file_atomic(kfile, reinterpret_cast<const uint8_t*>(payload.data()), payload.size(), 0600));
    g_cleanup_files.push_back(kfile);
    auto rb = read_file_bounded(kfile, 1 << 20);
    CHECK(rb && std::string(rb->begin(), rb->end()) == payload);
    auto fi = stat_path(kfile);
    CHECK(fi && fi->is_regular && !fi->is_dir && fi->size == payload.size());
    CHECK(fi && fi->mtime_sec > 1700000000);
    CHECK(private_to_user(kfile));
    CHECK(tmp_files_in(kdir) == 0);
    {
        std::vector<DirEntry> es;
        size_t skipped = 99;
        CHECK(list_dir(kdir, es, &skipped));
        CHECK(skipped == 0);
        CHECK(es.size() == 1 && es[0].name == "노래 🎵 😀.flac" && es[0].is_regular && !es[0].is_dir);
        std::vector<DirEntry> up;
        CHECK(list_dir(base + "/음악 폴더", up));
        CHECK(up.size() == 1 && up[0].name == "가수 🎤" && up[0].is_dir);
    }
    CHECK(!read_file_bounded(kfile, payload.size() - 1));   // over the bound
    CHECK(!read_file_bounded(kdir, 1 << 20));               // a directory is not a file
    CHECK(!read_file_bounded(kdir + "/없음", 1 << 20));

    // Replace keeps atomic semantics and leaves no temp; a stale temp is not reused.
    std::string stale = kfile + ".tmp" + std::to_string(my_pid());
    std::string junk = "stale";
    CHECK(write_file_atomic(stale, reinterpret_cast<const uint8_t*>(junk.data()), junk.size(), 0644));
    std::string v2 = "second version";
    CHECK(write_file_atomic(kfile, reinterpret_cast<const uint8_t*>(v2.data()), v2.size(), 0600));
    rb = read_file_bounded(kfile, 1 << 20);
    CHECK(rb && std::string(rb->begin(), rb->end()) == v2);
    CHECK(private_to_user(kfile));
    CHECK(!exists(stale));
    CHECK(tmp_files_in(kdir) == 0);

    // A non-private mode is not private (inherits on Windows, 0644 on POSIX).
    std::string pub = kdir + "/공개.txt";
    CHECK(write_file_atomic(pub, reinterpret_cast<const uint8_t*>(v2.data()), v2.size(), 0644));
    g_cleanup_files.push_back(pub);
    CHECK(exists(pub) && !private_to_user(pub));

    // rename_replace over an existing file.
    std::string a = kdir + "/a 가.txt", b = kdir + "/b 나.txt";
    std::string av = "AAA", bv = "BBBB";
    CHECK(write_file_atomic(a, reinterpret_cast<const uint8_t*>(av.data()), av.size(), 0600));
    CHECK(write_file_atomic(b, reinterpret_cast<const uint8_t*>(bv.data()), bv.size(), 0600));
    CHECK(rename_replace(a, b));
    CHECK(!exists(a));
    rb = read_file_bounded(b, 100);
    CHECK(rb && std::string(rb->begin(), rb->end()) == av);
    CHECK(!rename_replace(b, kdir));   // never over a directory
    g_cleanup_files.push_back(b);

    // fopen_utf8 round trip.
    std::string logf = kdir + "/로그 📜.log";
    if (FILE* f = fopen_utf8(logf, "ab")) { std::fputs("줄 하나\n", f); std::fclose(f); } else CHECK(false);
    if (FILE* f = fopen_utf8(logf, "ab")) { std::fputs("line 2\n", f); std::fclose(f); } else CHECK(false);
    rb = read_file_bounded(logf, 100);
    CHECK(rb && std::string(rb->begin(), rb->end()) == "줄 하나\nline 2\n");
    g_cleanup_files.push_back(logf);

    // Path longer than MAX_PATH (260 UTF-16 units; ~700 here), Korean components.
    std::string comp;
    for (int i = 0; i < 40; ++i) comp += "가";   // 40 code points, 120 UTF-8 bytes
    std::string longdir = base;
    std::vector<std::string> levels;
    for (int i = 0; i < 12; ++i) { longdir += "/" + std::to_string(i) + comp; levels.push_back(longdir); }
    CHECK(mkdirs(longdir, 0700));
    std::string longfile = longdir + "/아주 긴 경로의 파일 🎶.json";
#if defined(_WIN32)
    CHECK(win_path(longfile).size() > 400);
#endif
    std::string lv = "{\"long\":true}";
    CHECK(write_file_atomic(longfile, reinterpret_cast<const uint8_t*>(lv.data()), lv.size(), 0600));
    rb = read_file_bounded(longfile, 100);
    CHECK(rb && std::string(rb->begin(), rb->end()) == lv);
    CHECK(private_to_user(longfile));
    auto li = stat_path(longfile);
    CHECK(li && li->is_regular && li->size == lv.size());
    {
        std::vector<DirEntry> es;
        CHECK(list_dir(longdir, es) && es.size() == 1 && es[0].name == "아주 긴 경로의 파일 🎶.json");
    }
    std::string longfile2 = longdir + "/renamed.json";
    CHECK(rename_replace(longfile, longfile2));
    CHECK(exists(longfile2) && !exists(longfile));
    CHECK(remove_file(longfile2));
    for (auto it = levels.rbegin(); it != levels.rend(); ++it) CHECK(remove_dir(*it));

#if defined(_WIN32)
    // Conversions never go lossy.
    std::wstring w;
    CHECK(!widen(std::string("bad \xff utf8"), w));
    CHECK(win_path(std::string("bad \xff")).empty());
    CHECK(!write_file_atomic(kdir + "/bad\xff", reinterpret_cast<const uint8_t*>(v2.data()), v2.size(), 0600));
    wchar_t lone[2] = {0xD800, 0};
    CHECK(!narrow(lone));
    CHECK(win_path("C:/x/../y/./z") == L"\\\\?\\C:\\y\\z");
    CHECK(win_path("//server/share/a") == L"\\\\?\\UNC\\server\\share\\a");
    CHECK(win_path("\\\\?\\C:\\keep") == L"\\\\?\\C:\\keep");
#endif
}

static void test_quote() {
    CHECK(windows_quote_arg("plain") == "plain");
    CHECK(windows_quote_arg("") == "\"\"");
    CHECK(windows_quote_arg("a b") == "\"a b\"");
    CHECK(windows_quote_arg("a\"b") == "\"a\\\"b\"");
    CHECK(windows_quote_arg("a\\b") == "a\\b");
    CHECK(windows_quote_arg("a b\\") == "\"a b\\\\\"");
    CHECK(windows_quote_arg("\\\"") == "\"\\\\\\\"\"");
}

static void test_proc() {
    CHECK(!idle_worker_timed_out(19999, 20000, 7000, 8000));
    CHECK(!idle_worker_timed_out(20000, 20000, 7000, 7999));
    CHECK(idle_worker_timed_out(20000, 20000, 7000, 8000));
    CHECK(!idle_worker_timed_out(119999, 20000, 7000, 7000));
    CHECK(idle_worker_timed_out(120000, 20000, 7000, 7000));
    CHECK(idle_worker_timed_out(20000, 20000, -1, 10));
    CHECK(idle_worker_timed_out(20000, 20000, 10, -1));
    std::string self = self_exe_path();
    CHECK(!self.empty() && exists(self));

    // Arguments survive quoting (Korean, emoji, quotes, backslashes, empty).
    {
        std::vector<std::string> want = {"plain", "with space", "quo\"te", "back\\slash\\", "trail \\", "", "한국어 🎵", "tab\there", "\\\\server\\share"};
        SpawnOptions o;
        o.exe = self;
        o.args = {"--child", "args"};
        o.args.insert(o.args.end(), want.begin(), want.end());
        std::string err;
        auto p = Process::spawn(o, &err);
        CHECK(p != nullptr);
        if (p) {
            std::vector<std::string> got;
            std::string f;
            while (recv_frame(*p, f, 5000) == IoResult::Ok && !f.empty()) got.push_back(f.substr(1));
            CHECK(got == want);
            int code = -1;
            CHECK(p->wait(5000, &code) && code == 0);
        } else std::printf("spawn failed: %s\n", err.c_str());
    }
    // Framed echo, including a 1 MiB frame (both pipe directions under load).
    {
        SpawnOptions o;
        o.exe = self;
        o.args = {"--child", "echo"};
        auto p = Process::spawn(o);
        CHECK(p != nullptr);
        if (p) {
            std::string big(1 << 20, '\0');
            for (size_t i = 0; i < big.size(); ++i) big[i] = char(i * 131 + 7);
            for (const std::string& m : {std::string("/music/노래.flac"), big, std::string("x")}) {
                CHECK(send_frame(*p, m));
                std::string r;
                CHECK(recv_frame(*p, r, 10000) == IoResult::Ok && r == m);
            }
            p->close_stdin();
            int code = -1;
            CHECK(p->wait(5000, &code) && code == 0);
        }
    }
    // Read deadline on a hung child, then kill.
    {
        SpawnOptions o;
        o.exe = self;
        o.args = {"--child", "hang"};
        auto p = Process::spawn(o);
        CHECK(p != nullptr);
        if (p) {
            CHECK(send_frame(*p, "/x"));
            int64_t t0 = mono_now_ms();
            std::string r;
            CHECK(recv_frame(*p, r, 300) == IoResult::Timeout);
            int64_t dt = mono_now_ms() - t0;
            CHECK(dt >= 250 && dt < 3000);
            CHECK(!p->wait(0));
            CHECK(process_alive(p->pid()));
#if defined(_WIN32) || defined(__linux__)
            CHECK(p->cpu_time_ms() >= 0);
#endif
            p->kill();
            CHECK(p->wait(5000));
        }
    }
    // A crash ends the read with EOF and a non-zero exit code.
    {
        SpawnOptions o;
        o.exe = self;
        o.args = {"--child", "crash"};
        auto p = Process::spawn(o);
        CHECK(p != nullptr);
        if (p) {
            CHECK(send_frame(*p, "/crash"));
            std::string r;
            CHECK(recv_frame(*p, r, 10000) == IoResult::Eof);
            int code = 0;
            CHECK(p->wait(10000, &code) && code != 0);
        }
    }
    // Exit code passes through; a missing executable fails cleanly.
    {
        SpawnOptions o;
        o.exe = self;
        o.args = {"--child", "exit", "7"};
        auto p = Process::spawn(o);
        int code = -1;
        CHECK(p && p->wait(10000, &code) && code == 7);
        SpawnOptions bad;
        bad.exe = base_dir() + "/no-such-program";
        auto q = Process::spawn(bad);
#if defined(_WIN32)
        CHECK(q == nullptr);
#else
        CHECK(q && q->wait(5000, &code) && code == 127);   // fork succeeds, execv fails in the child
#endif
    }
    // Priority: idle class at spawn, and background mode from inside. An idle
    // child can be starved for a long time on a busy machine: generous deadline.
    {
        SpawnOptions o;
        o.exe = self;
        o.args = {"--child", "prio"};
        o.low_priority = true;
        auto p = Process::spawn(o);
        std::string r;
        int64_t t0 = mono_now_ms();
        CHECK(p && recv_frame(*p, r, 120000) == IoResult::Ok && r == "idle");
        std::printf("idle child answered after %lld ms (cpu %lld ms)\n", static_cast<long long>(mono_now_ms() - t0),
                    static_cast<long long>(p ? p->cpu_time_ms() : -1));
        SpawnOptions b;
        b.exe = self;
        b.args = {"--child", "bg"};
        auto q = Process::spawn(b);
        CHECK(q && recv_frame(*q, r, 5000) == IoResult::Ok && r == "1");
        b.low_priority = true;   // the scan worker: spawned idle, then background mode
        auto w = Process::spawn(b);
        CHECK(w && recv_frame(*w, r, 120000) == IoResult::Ok && r == "1");
    }
    // A read that timed out goes on where it stopped (`have`).
    {
        SpawnOptions o;
        o.exe = self;
        o.args = {"--child", "split"};
        auto p = Process::spawn(o);
        char buf[5] = {};
        size_t have = 0;
        int64_t end = mono_now_ms() + 30000;
        IoResult r = IoResult::Timeout;
        while (p && have < 2 && r == IoResult::Timeout && mono_now_ms() < end) r = p->read_exact(buf, 4, mono_now_ms() + 100, &have);
        CHECK(r == IoResult::Timeout && have == 2);
        CHECK(p && send_frame(*p, "go") && p->read_exact(buf, 4, mono_now_ms() + 30000, &have) == IoResult::Ok);
        CHECK(have == 4 && std::string(buf) == "abcd");
    }
    // A grandchild dies with its parent (Job object / PR_SET_PDEATHSIG).
    {
        SpawnOptions o;
        o.exe = self;
        o.args = {"--child", "spawn-hang"};
        auto p = Process::spawn(o);
        std::string r;
        CHECK(p && recv_frame(*p, r, 10000) == IoResult::Ok);
        int64_t gpid = std::atoll(r.c_str());
        CHECK(gpid > 0 && process_alive(gpid));
        if (p) { p->kill(); CHECK(p->wait(5000)); }
        bool gone = false;
        for (int i = 0; i < 100 && !gone; ++i) { gone = !process_alive(gpid); if (!gone) sleep_ms(50); }
        CHECK(gone);
    }
}

static void test_ipc() {
    g_cleanup_dirs.push_back(base_dir() + "/cfg");       // POSIX: the socket's directories
    g_cleanup_dirs.push_back(base_dir() + "/cfg/run");
    std::string ep = admin_endpoint(base_dir() + "/cfg");
    CHECK(ep == admin_endpoint(base_dir() + "/cfg"));
    CHECK(ep != admin_endpoint(base_dir() + "/cfg2"));
    std::string err;
    CHECK(!ipc_connect(ep, 100, &err) && err == "not_running");
    auto srv = IpcServer::listen(ep, &err);
    CHECK(srv != nullptr);
    if (!srv) { std::printf("listen failed: %s\n", err.c_str()); return; }
    CHECK(srv->endpoint_private());
    err.clear();
    CHECK(IpcServer::listen(ep, &err) == nullptr && err == "name_taken");

    // Request / response, several clients in a row (a fresh pipe instance each time).
    std::atomic<int> served{0};
    // (POSIX: the name_taken check above left one empty connection in the queue.)
    std::thread th([&] {
        while (served < 20) {
            auto c = srv->accept(5000);
            if (!c) break;
            std::string line;
            if (!c->read_line(line, 4096, 2000)) continue;
            std::string resp = "{\"ok\":true,\"echo\":" + line + "}\n";
            if (c->write_all(resp.data(), resp.size(), 2000)) ++served;
        }
    });
    int good = 0;
    for (int i = 0; i < 20; ++i) {
        auto c = ipc_connect(ep, 2000, &err);
        if (!c) { std::printf("connect %d failed: %s\n", i, err.c_str()); continue; }
        std::string req = "{\"cmd\":\"status\",\"n\":" + std::to_string(i) + ",\"이름\":\"코어\"}\n";
        std::string line;
        if (c->write_all(req.data(), req.size(), 2000) && c->read_line(line, 4096, 3000) &&
            line == "{\"ok\":true,\"echo\":" + req.substr(0, req.size() - 1) + "}")
            ++good;
    }
    th.join();
    CHECK(good == 20 && served == 20);

    // Over-long line is refused; accept times out; close() wakes a blocked accept.
    {
        std::thread t2([&] {
            auto c = srv->accept(5000);
            if (!c) return;
            std::string line;
            bool ok = c->read_line(line, 16, 2000);
            std::string r = ok ? "bad\n" : "refused\n";
            c->write_all(r.data(), r.size(), 1000);
        });
        auto c = ipc_connect(ep, 2000);
        std::string big(100, 'x');
        big += "\n";
        std::string line;
        CHECK(c && c->write_all(big.data(), big.size(), 2000) && c->read_line(line, 100, 3000) && line == "refused");
        t2.join();
    }
    int64_t t0 = mono_now_ms();
    CHECK(srv->accept(200) == nullptr);
    int64_t dt = mono_now_ms() - t0;
    CHECK(dt >= 150 && dt < 3000);
    std::atomic<bool> woke{false};
    std::thread t3([&] { auto c = srv->accept(-1); woke = (c == nullptr); });
    sleep_ms(100);
    srv->close();
    t3.join();
    CHECK(woke);
    CHECK(!ipc_connect(ep, 300));
    srv.reset();
}

static void test_network_categories() {
    using platform::detail::NetworkRead;
    struct Row { NetworkRead status; NetCategory category; };
    auto read = [](std::initializer_list<Row> rows) {
        auto it = rows.begin();
        return platform::detail::read_categories([&](std::string& id, NetCategory& category) {
            if (it == rows.end()) return NetworkRead::End;
            id = "same-adapter";
            category = it->category;
            return (it++)->status;
        });
    };
    const Row trusted{NetworkRead::Item, NetCategory::Private};
    const Row untrusted{NetworkRead::Item, NetCategory::Public};
    const Row failed{NetworkRead::CategoryFailed, NetCategory::Unknown};
    CHECK(read({trusted}).categories.at("same-adapter") == NetCategory::Private);
    CHECK(read({untrusted}).categories.at("same-adapter") == NetCategory::Public);
    CHECK(read({trusted, untrusted}).categories.at("same-adapter") == NetCategory::Public);
    CHECK(read({untrusted, trusted}).categories.at("same-adapter") == NetCategory::Public);
    auto missing = read({trusted, failed, trusted});
    CHECK(!missing.complete && missing.categories.at("same-adapter") == NetCategory::Unknown);
    auto partial = read({trusted, {NetworkRead::Failed, NetCategory::Unknown}});
    CHECK(!partial.complete && partial.categories.empty());
    CHECK(read({}).categories.empty());
    CHECK(read({trusted}).complete);
}

static void test_ifaces() {
#ifdef _WIN32
    InterfaceQueryScope scope;
#endif
    std::string err;
    auto all = list_iface_addrs(&err);
    CHECK(err.empty());
    CHECK(!all.empty());
    bool loop = false;
    for (auto& a : all) {
        std::printf("iface %-28s idx=%-3u %-40s /%-3d up=%d mc=%d lo=%d tun=%d cat=%s\n", a.name.c_str(), a.index, a.ip.c_str(),
                    a.prefix, int(a.up), int(a.multicast), int(a.loopback), int(a.tunnel), net_category_name(a.category));
        if (a.loopback || a.ip == "127.0.0.1" || a.ip == "::1") loop = true;
#if defined(_WIN32)
        CHECK(a.category != NetCategory::NotApplicable);
        CHECK(!a.id.empty() && a.id.front() == '{');
#else
        CHECK(a.category == NetCategory::NotApplicable);
#endif
    }
    CHECK(loop);
    CHECK(category_allows_serving(NetCategory::Private));
    CHECK(category_allows_serving(NetCategory::Domain));
    CHECK(category_allows_serving(NetCategory::NotApplicable));
    CHECK(!category_allows_serving(NetCategory::Public));
    CHECK(!category_allows_serving(NetCategory::Unknown));
    std::set<std::string> serving;
    for (auto& a : serving_iface_addrs()) {
        CHECK(a.up && category_allows_serving(a.category));
        serving.insert(a.ip);
    }
    // What the listener would bind is a subset of the serving adapters.
    for (auto& l : eligible_local_addrs(true)) {
        std::printf("bind-eligible %s (%s, %s)\n", l.ip.c_str(), l.ifname.c_str(), addr_class_name(l.cls));
        CHECK(serving.count(l.ip) == 1);
    }
#if defined(_WIN32)
    for (auto& a : all)
        if (a.category == NetCategory::Public || a.category == NetCategory::Unknown) {
            CHECK(serving.count(a.ip) == 0);
            for (auto& l : eligible_local_addrs(true)) CHECK(l.ip != a.ip);
        }
#endif
}

static void test_power() {
    const PowerPolicy saving{true}, normal{false};
    CHECK(saving.allows_scan(true) && !saving.allows_scan(false));
    CHECK(saving.allows_stream(false) && !saving.allows_stream(true));
    CHECK(normal.allows_scan(true) && normal.allows_scan(false));
    CHECK(normal.allows_stream(false) && normal.allows_stream(true));
    CHECK(awake_holders() == 0);
    CHECK(!awake_request_active());
    {
        AwakeGuard a;
        CHECK(awake_holders() == 1);
#if defined(_WIN32)
        CHECK(awake_request_active());
#endif
        std::thread t([] {
            AwakeGuard b;
            CHECK(awake_holders() == 2);
        });
        t.join();
        CHECK(awake_holders() == 1);
#if defined(_WIN32)
        CHECK(awake_request_active());   // not tied to the thread that ended
#endif
    }
    CHECK(awake_holders() == 0);
    CHECK(!awake_request_active());
    std::printf("battery_saver=%d\n", int(battery_saver_on()));
}

static void test_stop_with_parent() {
    CHECK(!stop_with_parent(0));
    CHECK(!stop_with_parent(-1));
    CHECK(!stop_with_parent(4294967296LL));
#if defined(_WIN32)
    SpawnOptions o;
    o.exe = self_exe_path();
    o.args = {"--child", "stop-parent"};
    auto p = Process::spawn(o);
    std::string r;
    CHECK(p && recv_frame(*p, r, 15000) == IoResult::Ok && r == "1");
    int code = -1;
    CHECK(p && p->wait(15000, &code) && code == 0);
#else
    CHECK(stop_with_parent(int64_t(::getppid())));
    CHECK(!stop_with_parent(int64_t(::getppid()) + 1));
#endif
}

static void test_signal() {
    // Cross-process graceful stop: named event (Windows) / SIGTERM (POSIX).
    {
        SpawnOptions o;
        o.exe = self_exe_path();
        o.args = {"--child", "stopwait"};
        auto p = Process::spawn(o);
        std::string r;
        CHECK(p && recv_frame(*p, r, 10000) == IoResult::Ok && r == "ready");
        if (p) {
#if defined(_WIN32)
            std::wstring name;
            widen(stop_event_name(p->pid()), name);
            HANDLE ev = OpenEventW(EVENT_MODIFY_STATE, FALSE, name.c_str());
            CHECK(ev != nullptr);
            if (ev) { SetEvent(ev); CloseHandle(ev); }
#else
            ::kill(pid_t(p->pid()), SIGTERM);
#endif
            int code = -1;
            CHECK(p->wait(10000, &code) && code == 0);
        }
    }
    install_stop_handlers();
    CHECK(!stop_requested());
    int64_t t0 = mono_now_ms();
    CHECK(!wait_for_stop(150));
    CHECK(mono_now_ms() - t0 >= 120);
    // wake_wait() returns an idle wait early without requesting a stop.
    {
        int64_t w0 = mono_now_ms();
        std::thread wk([] { sleep_ms(50); wake_wait(); });
        CHECK(!wait_for_stop(2000));
        wk.join();
        int64_t dt = mono_now_ms() - w0;
        CHECK(dt < 1000);
        CHECK(!stop_requested());
    }
#if defined(_WIN32)
    CHECK(stop_event_name(42) == "Local\\fidenne-core-stop-42");
    std::wstring name;
    widen(stop_event_name(my_pid()), name);
    HANDLE ev = OpenEventW(EVENT_MODIFY_STATE, FALSE, name.c_str());
    CHECK(ev != nullptr);
    if (ev) { SetEvent(ev); CloseHandle(ev); }
#else
    CHECK(stop_event_name(42).empty());
    std::raise(SIGTERM);
#endif
    CHECK(wait_for_stop(2000));
    CHECK(stop_requested());
    request_stop();
    CHECK(stop_requested());
}

int main(int argc, char** argv) {
    auto args = utf8_args(argc, argv);
    if (args.size() > 1 && args[1] == "--child") return child_main(args);
#if !defined(_WIN32)
    std::signal(SIGPIPE, SIG_IGN);
#endif
    test_quote();
    test_path_rules();
    test_fspath();
    test_proc();
    test_ipc();
    test_network_categories();
    test_ifaces();
    test_power();
    test_stop_with_parent();   // in a child process: registers a permanent parent watch
    test_signal();   // last: it leaves this process in the "stop requested" state
    for (auto it = g_cleanup_files.rbegin(); it != g_cleanup_files.rend(); ++it) remove_file(*it);
    for (auto it = g_cleanup_dirs.rbegin(); it != g_cleanup_dirs.rend(); ++it) remove_dir(*it);
    std::printf("platform tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
