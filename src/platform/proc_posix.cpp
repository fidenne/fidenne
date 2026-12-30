// SPDX-License-Identifier: Apache-2.0
// POSIX child processes: fork + execv with O_CLOEXEC pipes (as the scanner's
// WorkerClient does today). The caller ignores SIGPIPE (signal.hpp).
#if !defined(_WIN32)

#include "platform/proc.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#if defined(__linux__)
#include <sys/prctl.h>
#include <sys/syscall.h>
#endif
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

namespace fidenne::platform {

namespace {
bool cloexec_pipe(int fds[2]) {
#if defined(__linux__)
    return ::pipe2(fds, O_CLOEXEC) == 0;
#else
    if (::pipe(fds) != 0) return false;
    ::fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    ::fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    return true;
#endif
}
} // namespace

struct Process::Impl {
    pid_t pid = -1;
    int in = -1, out = -1;
    bool reaped = false;
    int code = -1;

    bool reap(bool block) {
        if (reaped) return true;
        int st = 0;
        pid_t r;
        do { r = ::waitpid(pid, &st, block ? 0 : WNOHANG); } while (r < 0 && errno == EINTR);
        if (r != pid) return false;
        reaped = true;
        code = WIFEXITED(st) ? WEXITSTATUS(st) : WIFSIGNALED(st) ? 128 + WTERMSIG(st) : -1;
        return true;
    }
};

Process::Process(std::unique_ptr<Impl> i) : impl_(std::move(i)) {}

Process::~Process() {
    if (!impl_) return;
    if (!impl_->reaped) { ::kill(impl_->pid, SIGKILL); impl_->reap(true); }
    if (impl_->in >= 0) ::close(impl_->in);
    if (impl_->out >= 0) ::close(impl_->out);
}

std::unique_ptr<Process> Process::spawn(const SpawnOptions& o, std::string* err) {
    auto fail = [&](const char* step) -> std::unique_ptr<Process> { if (err) *err = step; return nullptr; };
    // Everything the child needs is prepared before fork (no allocation after it).
    std::vector<std::string> av;
    av.push_back(o.exe);
    av.insert(av.end(), o.args.begin(), o.args.end());
    std::vector<char*> argv;
    for (auto& s : av) argv.push_back(s.data());
    argv.push_back(nullptr);
    int a[2], b[2];
    if (!cloexec_pipe(a)) return fail("pipe");
    if (!cloexec_pipe(b)) { ::close(a[0]); ::close(a[1]); return fail("pipe"); }
    pid_t parent = ::getpid();
    pid_t p = ::fork();
    if (p < 0) { for (int fd : {a[0], a[1], b[0], b[1]}) ::close(fd); return fail("fork"); }
    if (p == 0) {
#if defined(__linux__)
        if (o.die_with_parent) {
            ::prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0);
            if (::getppid() != parent) ::_exit(127);   // the parent died before prctl
        }
#else
        (void)parent;
#endif
        ::dup2(a[0], 0);
        ::dup2(b[1], 1);
        int devnull = ::open("/dev/null", O_WRONLY);
        if (devnull >= 0) ::dup2(devnull, 2);
        if (o.low_priority) ::setpriority(PRIO_PROCESS, 0, 19);
        ::execv(argv[0], argv.data());
        ::_exit(127);
    }
    ::close(a[0]);
    ::close(b[1]);
    auto impl = std::make_unique<Impl>();
    impl->pid = p;
    impl->in = a[1];
    impl->out = b[0];
    return std::unique_ptr<Process>(new Process(std::move(impl)));
}

bool Process::write_all(const void* p, size_t n) {
    if (impl_->in < 0) return false;
    size_t put = 0;
    while (put < n) {
        ssize_t r = ::write(impl_->in, static_cast<const char*>(p) + put, n - put);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        put += size_t(r);
    }
    return true;
}

IoResult Process::read_exact(void* p, size_t n, int64_t deadline_ms, size_t* have) {
    size_t local = 0;
    size_t& got = have ? *have : local;
    while (got < n) {
        int64_t left = deadline_ms - mono_now_ms();
        if (left <= 0) return IoResult::Timeout;
        struct pollfd pf{impl_->out, POLLIN, 0};
        int pr = ::poll(&pf, 1, int(std::min<int64_t>(left, 1000)));
        if (pr < 0 && errno == EINTR) continue;
        if (pr < 0) return IoResult::Error;
        if (pr == 0) continue;
        ssize_t r = ::read(impl_->out, static_cast<char*>(p) + got, n - got);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) return IoResult::Error;
        if (r == 0) return IoResult::Eof;
        got += size_t(r);
    }
    return IoResult::Ok;
}

void Process::close_stdin() {
    if (impl_->in >= 0) { ::close(impl_->in); impl_->in = -1; }
}

bool Process::wait(int timeout_ms, int* code) {
    if (timeout_ms < 0) impl_->reap(true);
    else {
        int64_t end = mono_now_ms() + timeout_ms;
        while (!impl_->reap(false) && mono_now_ms() < end) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (!impl_->reaped) return false;
    if (code) *code = impl_->code;
    return true;
}

void Process::kill() {
    if (!impl_->reaped) ::kill(impl_->pid, SIGKILL);
}

int64_t Process::pid() const { return impl_->pid; }

int64_t Process::cpu_time_ms() const {
#if defined(__linux__)
    if (impl_->reaped) return -1;
    std::string path = "/proc/" + std::to_string(impl_->pid) + "/stat";
    FILE* f = std::fopen(path.c_str(), "r");
    if (!f) return -1;
    char buf[1024];
    size_t n = std::fread(buf, 1, sizeof buf - 1, f);
    std::fclose(f);
    buf[n] = 0;
    const char* rp = std::strrchr(buf, ')');
    if (!rp) return -1;
    // Fields after ")": 3 state ... 14 utime 15 stime (clock ticks).
    unsigned long long ut = 0, st = 0;
    if (std::sscanf(rp + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &ut, &st) != 2) return -1;
    long hz = ::sysconf(_SC_CLK_TCK);
    return hz > 0 ? int64_t((ut + st) * 1000 / (unsigned long long)hz) : -1;
#else
    return -1;
#endif
}

int64_t mono_now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

void stdio_binary() {}

bool enter_background_mode() {
    bool ok = ::setpriority(PRIO_PROCESS, 0, 19) == 0;
#if defined(__linux__) && defined(SYS_ioprio_set)
    constexpr int kWhoProcess = 1, kClassIdle = 3, kClassShift = 13;
    ok = ::syscall(SYS_ioprio_set, kWhoProcess, 0, kClassIdle << kClassShift) == 0 && ok;
#endif
    return ok;
}

std::vector<std::string> utf8_args(int argc, char** argv) {
    std::vector<std::string> v;
    for (int i = 0; i < argc; ++i) v.emplace_back(argv[i] ? argv[i] : "");
    return v;
}

std::string self_exe_path() {
#if defined(__APPLE__)
    char buf[PATH_MAX];
    uint32_t sz = sizeof buf;
    if (_NSGetExecutablePath(buf, &sz) != 0) return {};
    char real[PATH_MAX];
    return ::realpath(buf, real) ? std::string(real) : std::string(buf);
#else
    char buf[PATH_MAX];
    ssize_t n = ::readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n <= 0) return {};
    return std::string(buf, size_t(n));
#endif
}

bool process_alive(int64_t pid) {
    if (pid <= 0) return false;
#if defined(__linux__)
    std::string path = "/proc/" + std::to_string(pid) + "/stat";
    FILE* f = std::fopen(path.c_str(), "r");
    if (!f) return false;
    char buf[512];
    size_t n = std::fread(buf, 1, sizeof buf - 1, f);
    std::fclose(f);
    buf[n] = 0;
    const char* rp = std::strrchr(buf, ')');
    if (!rp || rp[1] != ' ') return true;
    char st = rp[2];
    return st != 'Z' && st != 'X';
#else
    return ::kill(pid_t(pid), 0) == 0 || errno == EPERM;
#endif
}

} // namespace fidenne::platform

#endif
