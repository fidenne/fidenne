// SPDX-License-Identifier: Apache-2.0
#include "log.hpp"
#include "util.hpp"

#include <cstdio>
#include <ctime>
#include <mutex>
#if defined(_WIN32)
#include "platform/fspath.hpp"   // C-08: UTF-16 paths for the log files
#else
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fidenne::log {

namespace {
std::mutex g_mu;
std::string g_dir;
FILE* g_file = nullptr;
bool g_stderr = true;
Level g_level = Level::Info;
std::string g_last_error;
constexpr long kMaxFile = 10L * 1024 * 1024;
constexpr int kMaxFiles = 5;
constexpr int64_t kMaxAgeSec = 14 * 24 * 3600;

std::string path_n(int n) { return g_dir + "/core.log" + (n ? "." + std::to_string(n) : ""); }

#if defined(_WIN32)
// C-08 Windows seam. The log files inherit the config dir's user-only ACL.
bool mtime_of(const std::string& p, int64_t& m) {
    auto i = platform::stat_path(p);
    if (!i) return false;
    m = i->mtime_sec;
    return true;
}
void remove_path(const std::string& p) { platform::remove_file(p); }
void move_path(const std::string& a, const std::string& b) { platform::rename_replace(a, b); }
FILE* open_log(const std::string& p) { return platform::fopen_utf8(p, "ab"); }
void utc_tm(time_t t, struct tm* out) { gmtime_s(out, &t); }
#else
bool mtime_of(const std::string& p, int64_t& m) {
    struct stat st{};
    if (stat(p.c_str(), &st) != 0) return false;
    m = st.st_mtime;
    return true;
}
void remove_path(const std::string& p) { unlink(p.c_str()); }
void move_path(const std::string& a, const std::string& b) { rename(a.c_str(), b.c_str()); }
FILE* open_log(const std::string& p) {
    FILE* f = fopen(p.c_str(), "a");
    if (f) fchmod(fileno(f), 0640);
    return f;
}
void utc_tm(time_t t, struct tm* out) { gmtime_r(&t, out); }
#endif

void prune_old() {
    for (int i = 1; i < kMaxFiles + 3; ++i) {
        int64_t mtime = 0;
        std::string p = path_n(i);
        if (mtime_of(p, mtime)) {
            if (i >= kMaxFiles || now_unix_sec() - mtime > kMaxAgeSec) remove_path(p);
        }
    }
}

void rotate_locked() {
    if (g_file) { fclose(g_file); g_file = nullptr; }
    for (int i = kMaxFiles - 1; i >= 1; --i) move_path(path_n(i - 1), path_n(i));
    prune_old();
    g_file = open_log(path_n(0));
}

const char* lvname(Level l) {
    switch (l) { case Level::Debug: return "debug"; case Level::Info: return "info";
                 case Level::Warn: return "warn"; default: return "error"; }
}
} // namespace

void init(const std::string& dir, bool also_stderr) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_dir = dir; g_stderr = also_stderr;
    if (!dir.empty()) {
        mkdirs(dir, 0750);
        prune_old();
        g_file = open_log(path_n(0));
    }
}

void set_level(Level lv) { g_level = lv; }

std::string word(const std::string& s) {
    std::string o;
    for (char c : s) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.' || c == ':')
            o += c;
        else o += '_';
        if (o.size() >= 64) break;
    }
    return o;
}

void event(Level lv, const char* code, std::initializer_list<Field> fields) {
    if (lv < g_level) return;
    char ts[32];
    time_t t = time(nullptr);
    struct tm tmv; utc_tm(t, &tmv);
    strftime(ts, sizeof ts, "%Y-%m-%dT%H:%M:%SZ", &tmv);
    std::string line = std::string(ts) + " " + lvname(lv) + " " + code;
    for (const auto& f : fields) {
        line += " "; line += f.key; line += "=";
        if (auto* i = std::get_if<int64_t>(&f.value)) line += std::to_string(*i);
        else line += word(std::get<std::string>(f.value));
    }
    line += "\n";
    std::lock_guard<std::mutex> lk(g_mu);
    if (lv == Level::Error) g_last_error = line;
    if (g_stderr) fputs(line.c_str(), stderr);
    if (g_file) {
        fputs(line.c_str(), g_file);
        fflush(g_file);
        if (ftell(g_file) > kMaxFile) rotate_locked();
    }
}

std::string last_error_line() { std::lock_guard<std::mutex> lk(g_mu); return g_last_error; }

} // namespace fidenne::log
