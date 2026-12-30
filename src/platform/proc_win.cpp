// SPDX-License-Identifier: Apache-2.0
// Windows child processes: CreateProcessW + private named pipes + Job Object.
#if defined(_WIN32)

#include "platform/proc.hpp"
#include "platform/fspath.hpp"
#include "platform/win_internal.hpp"

#include <bcrypt.h>
#include <fcntl.h>
#include <io.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cwchar>

namespace fidenne::platform {

namespace {

void close_h(HANDLE& h) {
    if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
    h = INVALID_HANDLE_VALUE;
}

// One private pipe: our end is the overlapped server end, the child's end is a
// synchronous, inheritable client end. The random name makes squatting it in
// advance impractical; FILE_FLAG_FIRST_PIPE_INSTANCE makes it fail if someone did.
bool make_pipe(bool child_reads, HANDLE& ours, HANDLE& theirs) {
    static std::atomic<unsigned> counter{0};
    unsigned long long rnd = 0;
    if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&rnd), sizeof rnd, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) return false;
    wchar_t name[128];
    std::swprintf(name, 128, L"\\\\.\\pipe\\fidenne-proc-%lu-%u-%016llx", GetCurrentProcessId(), counter++, rnd);
    win::PrivateSa sa(win::SdKind::Kernel);
    if (!sa.ok()) return false;
    DWORD open_mode = (child_reads ? PIPE_ACCESS_OUTBOUND : PIPE_ACCESS_INBOUND) | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE;
    ours = CreateNamedPipeW(name, open_mode, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1,
                            64 * 1024, 64 * 1024, 0, sa.get());
    if (ours == INVALID_HANDLE_VALUE) return false;
    SECURITY_ATTRIBUTES inh{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    theirs = CreateFileW(name, child_reads ? GENERIC_READ : GENERIC_WRITE, 0, &inh, OPEN_EXISTING, 0, nullptr);
    if (theirs == INVALID_HANDLE_VALUE) { close_h(ours); return false; }
    return true;
}

} // namespace

struct Process::Impl {
    HANDLE proc = nullptr;
    HANDLE job = nullptr;
    HANDLE in = INVALID_HANDLE_VALUE;    // our write end -> child's stdin
    HANDLE out = INVALID_HANDLE_VALUE;   // our read end <- child's stdout
    DWORD pid = 0;
};

Process::Process(std::unique_ptr<Impl> i) : impl_(std::move(i)) {}

Process::~Process() {
    if (!impl_) return;
    if (impl_->proc) {
        if (WaitForSingleObject(impl_->proc, 0) != WAIT_OBJECT_0) {
            TerminateProcess(impl_->proc, 137);
            WaitForSingleObject(impl_->proc, 5000);
        }
        CloseHandle(impl_->proc);
    }
    close_h(impl_->in);
    close_h(impl_->out);
    if (impl_->job) CloseHandle(impl_->job);   // KILL_ON_JOB_CLOSE: anything the child started goes too
}

std::unique_ptr<Process> Process::spawn(const SpawnOptions& o, std::string* err) {
    auto fail = [&](const char* step) -> std::unique_ptr<Process> { if (err) *err = step; return nullptr; };
    std::wstring app;
    if (o.exe.empty() || !widen(o.exe, app)) return fail("exe");
    std::replace(app.begin(), app.end(), L'/', L'\\');
    std::string cmd = windows_quote_arg(o.exe);
    for (auto& a : o.args) {
        if (a.find('\0') != std::string::npos) return fail("arg");
        cmd += ' ';
        cmd += windows_quote_arg(a);
    }
    std::wstring wcmd;
    if (!widen(cmd, wcmd) || wcmd.size() >= 32767) return fail("cmdline");

    HANDLE in_ours = INVALID_HANDLE_VALUE, in_theirs = INVALID_HANDLE_VALUE;
    HANDLE out_ours = INVALID_HANDLE_VALUE, out_theirs = INVALID_HANDLE_VALUE;
    if (!make_pipe(true, in_ours, in_theirs)) return fail("pipe");
    if (!make_pipe(false, out_ours, out_theirs)) { close_h(in_ours); close_h(in_theirs); return fail("pipe"); }
    SECURITY_ATTRIBUTES inh{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE nul = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inh, OPEN_EXISTING, 0, nullptr);
    auto close_all = [&] { close_h(in_ours); close_h(in_theirs); close_h(out_ours); close_h(out_theirs); close_h(nul); };
    if (nul == INVALID_HANDLE_VALUE) { close_all(); return fail("nul"); }

    // Only these three handles reach the child.
    HANDLE inherit[3] = {in_theirs, out_theirs, nul};
    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    std::vector<uint8_t> attr_buf(attr_size);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    if (!InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size)) { close_all(); return fail("attrs"); }
    if (!UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof inherit, nullptr, nullptr)) {
        DeleteProcThreadAttributeList(attrs);
        close_all();
        return fail("attrs");
    }
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = in_theirs;
    si.StartupInfo.hStdOutput = out_theirs;
    si.StartupInfo.hStdError = nul;
    si.lpAttributeList = attrs;
    DWORD flags = EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW | CREATE_SUSPENDED |
                  (o.low_priority ? IDLE_PRIORITY_CLASS : 0);
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(app.c_str(), wcmd.data(), nullptr, nullptr, TRUE, flags, nullptr, nullptr, &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(attrs);
    close_h(in_theirs);
    close_h(out_theirs);
    close_h(nul);
    if (!ok) { close_all(); return fail("create_process"); }

    // Job first, then resume: the child never runs outside it.
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
    li.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION | (o.die_with_parent ? JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE : 0);
    if (!job || !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li) ||
        !AssignProcessToJobObject(job, pi.hProcess)) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 5000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        if (job) CloseHandle(job);
        close_all();
        return fail("job");
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);

    auto impl = std::make_unique<Impl>();
    impl->proc = pi.hProcess;
    impl->job = job;
    impl->in = in_ours;
    impl->out = out_ours;
    impl->pid = pi.dwProcessId;
    return std::unique_ptr<Process>(new Process(std::move(impl)));
}

bool Process::write_all(const void* p, size_t n) {
    if (impl_->in == INVALID_HANDLE_VALUE) return false;
    // A child that exits ends the write instead of leaving it pending.
    return win::ov_write_all(impl_->in, p, n, -1, impl_->proc);
}

IoResult Process::read_exact(void* p, size_t n, int64_t deadline_ms, size_t* filled) {
    size_t local = 0;
    size_t& have = filled ? *filled : local;
    while (have < n) {
        int64_t left = deadline_ms - mono_now_ms();
        if (left <= 0) return IoResult::Timeout;
        size_t got = 0;
        IoResult r = win::ov_read(impl_->out, static_cast<char*>(p) + have, n - have, &got,
                                  int(std::min<int64_t>(left, 0x7fffffff)));
        have += got;
        if (r == IoResult::Ok) continue;
        if (r == IoResult::Timeout && have < n && deadline_ms - mono_now_ms() > 0) continue;
        return r;
    }
    return IoResult::Ok;
}

void Process::close_stdin() { close_h(impl_->in); }

bool Process::wait(int timeout_ms, int* code) {
    if (WaitForSingleObject(impl_->proc, timeout_ms < 0 ? INFINITE : DWORD(timeout_ms)) != WAIT_OBJECT_0) return false;
    DWORD c = 0;
    GetExitCodeProcess(impl_->proc, &c);
    if (code) *code = int(c);
    return true;
}

void Process::kill() {
    if (WaitForSingleObject(impl_->proc, 0) != WAIT_OBJECT_0) TerminateProcess(impl_->proc, 137);
}

int64_t Process::pid() const { return int64_t(impl_->pid); }

int64_t Process::cpu_time_ms() const {
    FILETIME c, e, k, u;
    if (!GetProcessTimes(impl_->proc, &c, &e, &k, &u)) return -1;
    auto v = [](const FILETIME& f) { return (int64_t(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
    return (v(k) + v(u)) / 10000;
}

int64_t mono_now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

void stdio_binary() {
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
}

bool enter_background_mode() {
    // Lowers CPU, I/O and memory priority of this process together. Entering the
    // mode puts an IDLE_PRIORITY_CLASS process back to the normal class (measured,
    // Windows 11), so the CPU class is set again afterwards; I/O stays very low.
    bool background = SetPriorityClass(GetCurrentProcess(), PROCESS_MODE_BACKGROUND_BEGIN) != 0;
    return SetPriorityClass(GetCurrentProcess(), IDLE_PRIORITY_CLASS) != 0 && background;
}

std::vector<std::string> utf8_args(int argc, char** argv) {
    int n = 0;
    LPWSTR* w = CommandLineToArgvW(GetCommandLineW(), &n);
    std::vector<std::string> v;
    if (w) {
        for (int i = 0; i < n; ++i) {
            auto s = narrow(w[i]);
            v.push_back(s ? *s : std::string());
        }
        LocalFree(w);
        return v;
    }
    for (int i = 0; i < argc; ++i) v.emplace_back(argv[i] ? argv[i] : "");
    return v;
}

std::string self_exe_path() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        DWORD n = GetModuleFileNameW(nullptr, buf.data(), DWORD(buf.size()));
        if (n == 0) return {};
        if (n < buf.size()) { buf.resize(n); break; }
        if (buf.size() >= 32768) return {};
        buf.resize(buf.size() * 2);
    }
    auto s = narrow(buf);
    return s ? *s : std::string();
}

bool process_alive(int64_t pid) {
    if (pid <= 0) return false;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, DWORD(pid));
    if (!h) return GetLastError() == ERROR_ACCESS_DENIED;
    bool alive = WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
    CloseHandle(h);
    return alive;
}

} // namespace fidenne::platform

#endif
