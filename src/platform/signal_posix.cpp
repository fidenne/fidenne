// SPDX-License-Identifier: Apache-2.0
// POSIX stop requests: SIGINT / SIGTERM through a self-pipe.
#if !defined(_WIN32)

#include "platform/signal.hpp"
#include "platform/proc.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <unistd.h>

namespace fidenne::platform {

namespace {
std::atomic<bool> g_stop{false};
std::atomic<int64_t> g_parent{0};
int g_pipe[2] = {-1, -1};
std::once_flag g_once;

void wake() {
    if (g_pipe[1] >= 0) {
        char b = 1;
        (void)!::write(g_pipe[1], &b, 1);   // non-blocking; a full pipe already wakes
    }
}

extern "C" void on_stop_signal(int) {
    int saved = errno;
    g_stop.store(true);
    wake();
    errno = saved;
}

void init_pipe() {
    if (::pipe(g_pipe) != 0) { g_pipe[0] = g_pipe[1] = -1; return; }
    for (int fd : g_pipe) {
        ::fcntl(fd, F_SETFD, FD_CLOEXEC);
        ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
    }
}
} // namespace

void install_stop_handlers() {
    std::call_once(g_once, [] {
        init_pipe();
        struct sigaction sa{};
        sa.sa_handler = on_stop_signal;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = SA_RESTART;
        ::sigaction(SIGINT, &sa, nullptr);
        ::sigaction(SIGTERM, &sa, nullptr);
        struct sigaction ign{};
        ign.sa_handler = SIG_IGN;
        sigemptyset(&ign.sa_mask);
        ::sigaction(SIGPIPE, &ign, nullptr);
    });
}

bool stop_requested() {
    const auto pid = g_parent.load();
    if (pid && static_cast<int64_t>(::getppid()) != pid) g_stop.store(true);
    return g_stop.load();
}

bool wait_for_stop(int timeout_ms) {
    if (stop_requested()) return true;
    // Bound the interval to re-check reparenting, even when idle. No detached
    // thread, no impact on the headless idle loop, and no PID-reuse probe.
    if (g_parent.load() && (timeout_ms < 0 || timeout_ms > 1000)) timeout_ms = 1000;
    if (g_pipe[0] < 0) {   // handlers not installed: plain sleep-poll
        int64_t end = mono_now_ms() + timeout_ms;
        while (!g_stop && (timeout_ms < 0 || mono_now_ms() < end)) { struct pollfd none{}; ::poll(&none, 0, 10); }
        return stop_requested();
    }
    int64_t end = mono_now_ms() + timeout_ms;
    for (;;) {
        int left = timeout_ms < 0 ? -1 : int(std::max<int64_t>(0, end - mono_now_ms()));
        struct pollfd pf{g_pipe[0], POLLIN, 0};
        int pr = ::poll(&pf, 1, left);
        if (pr < 0 && errno == EINTR) { if (g_stop) return true; continue; }
        if (pr > 0) { char buf[64]; while (::read(g_pipe[0], buf, sizeof buf) > 0) {} }
        return stop_requested();
    }
}

void wake_wait() {
    wake();
}

void request_stop() {
    g_stop.store(true);
    wake();
}

void stop_finished() {}

std::string stop_event_name(int64_t) { return {}; }

bool stop_with_parent(int64_t pid) {
    if (pid <= 0 || static_cast<int64_t>(::getppid()) != pid) return false;
    g_parent.store(pid);
    return !stop_requested();
}

} // namespace fidenne::platform

#endif
