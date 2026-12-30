// SPDX-License-Identifier: Apache-2.0
// Child processes with stdin/stdout pipes (C-08), for the scan worker and for
// the desktop app supervising fidenne-cored.
//
// POSIX: fork + execv, O_CLOEXEC pipes, stderr -> /dev/null; Linux adds
// PR_SET_PDEATHSIG so the child dies with this process.
// Windows: CreateProcessW with a quoted UTF-16 command line; the pipes are
// private named pipes (overlapped on our side, so reads have deadlines) and
// only those handles are inherited (PROC_THREAD_ATTRIBUTE_HANDLE_LIST); the
// child is placed in a Job Object with KILL_ON_JOB_CLOSE (it dies with us)
// and DIE_ON_UNHANDLED_EXCEPTION (a crash never waits on an error dialog).
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "platform/io.hpp"

namespace fidenne::platform {

// CPU already spent on earlier files does not count. Missing CPU time
// falls back to the normal wall-clock deadline.
inline bool idle_worker_timed_out(int64_t wall_ms, int timeout_ms, int64_t cpu_start, int64_t cpu_now) {
    return wall_ms >= 120000 ||
           (wall_ms >= timeout_ms && (cpu_now < 0 || cpu_start < 0 || cpu_now - cpu_start >= 1000));
}

struct SpawnOptions {
    std::string exe;                    // absolute path, UTF-8
    std::vector<std::string> args;      // argv[1..], UTF-8
    bool low_priority = false;          // Windows IDLE_PRIORITY_CLASS; POSIX nice 19 (see cpu_time_ms)
    bool die_with_parent = true;        // Job object / PR_SET_PDEATHSIG
};

class Process {
public:
    // nullptr on failure; `err` names the failing step.
    static std::unique_ptr<Process> spawn(const SpawnOptions& o, std::string* err = nullptr);
    ~Process();   // kills (if still running) and reaps
    Process(const Process&) = delete;
    Process& operator=(const Process&) = delete;

    bool write_all(const void* p, size_t n);
    // Reads exactly n bytes from the child's stdout before `deadline_ms` (mono_ms clock).
    // `have`, when given, is how many bytes are in p already, on entry and on return: a read
    // that timed out can go on where it stopped.
    IoResult read_exact(void* p, size_t n, int64_t deadline_ms, size_t* have = nullptr);
    void close_stdin();
    // true once the child has exited (sets *code); false on timeout. timeout_ms < 0 waits forever.
    bool wait(int timeout_ms, int* code = nullptr);
    void kill();
    int64_t pid() const;
    // CPU time (user + kernel) the child has used, in ms; -1 if unknown. A
    // read deadline that passes while this stays near zero means the child was
    // starved, not hung: on Windows an IDLE_PRIORITY_CLASS child gets no CPU
    // at all while normal-priority work keeps every core busy (measured, C-08).
    int64_t cpu_time_ms() const;

    struct Impl;
private:
    explicit Process(std::unique_ptr<Impl> i);
    std::unique_ptr<Impl> impl_;
};

// Monotonic milliseconds (same clock as fidenne::mono_ms).
int64_t mono_now_ms();
// Child side: switch stdin/stdout to binary mode (Windows; no-op on POSIX).
void stdio_binary();
// Child side: lowest CPU and I/O priority for this process (Windows
// PROCESS_MODE_BACKGROUND_BEGIN; Linux nice 19 + idle I/O class).
bool enter_background_mode();
// The program's arguments as UTF-8 (Windows: from GetCommandLineW, so non-ACP
// characters survive; POSIX: argv as is).
std::vector<std::string> utf8_args(int argc, char** argv);
// Absolute path of the running executable, UTF-8.
std::string self_exe_path();
// True while a process with this id exists and has not exited (zombies count as exited).
bool process_alive(int64_t pid);

// Quotes one argument for a Windows command line so that CommandLineToArgvW
// and the MSVC runtime give it back unchanged. Pure; tested on every platform.
inline std::string windows_quote_arg(const std::string& a) {
    if (!a.empty() && a.find_first_of(" \t\n\v\"") == std::string::npos) return a;
    std::string q = "\"";
    for (size_t i = 0;; ++i) {
        size_t bs = 0;
        while (i < a.size() && a[i] == '\\') { ++i; ++bs; }
        if (i == a.size()) { q.append(bs * 2, '\\'); break; }
        if (a[i] == '"') { q.append(bs * 2 + 1, '\\'); q += '"'; }
        else { q.append(bs, '\\'); q += a[i]; }
    }
    q += '"';
    return q;
}

} // namespace fidenne::platform
