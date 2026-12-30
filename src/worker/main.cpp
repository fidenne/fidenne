// SPDX-License-Identifier: GPL-3.0-only
// fidenne-scan-worker: parses one untrusted media file per request in its own
// process (FR-REL-02). A crash or hang here only costs the current file.
// Protocol on stdin/stdout: request = u32 BE length + raw path bytes (absolute;
// "F" in front of it = only the fingerprint is wanted, no pictures),
// reply = u32 BE length + JSON. Linux also enforces RLIMIT_FSIZE 0.
#include "library/artwork.hpp"
#include "library/probe.hpp"
#include "common/util.hpp"
#include "json.hpp"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include "platform/files.hpp"
#include "platform/fspath.hpp"
#ifdef _WIN32
#include "platform/proc.hpp"
#include <thread>
#include <chrono>
#else
#include <sys/prctl.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

using namespace fidenne;
using json = nlohmann::json;

namespace {

#ifdef _WIN32
bool read_full(int, void* p, size_t n) { return std::fread(p, 1, n, stdin) == n; }
bool write_full(int, const void* p, size_t n) {
    return std::fwrite(p, 1, n, stdout) == n && std::fflush(stdout) == 0;
}
#else
bool read_full(int fd, void* p, size_t n) {
    size_t got = 0;
    while (got < n) {
        ssize_t r = fileops::read(fd, static_cast<char*>(p) + got, n - got);
        if (r <= 0) return false;
        got += size_t(r);
    }
    return true;
}
bool write_full(int fd, const void* p, size_t n) {
    size_t put = 0;
    while (put < n) {
        ssize_t r = ::write(fd, static_cast<const char*>(p) + put, n - put);
        if (r <= 0) return false;
        put += size_t(r);
    }
    return true;
}

void limits() {
    struct rlimit as{1024ull << 20, 1024ull << 20};
    setrlimit(RLIMIT_AS, &as);
    struct rlimit zero{0, 0};
    setrlimit(RLIMIT_FSIZE, &zero);
    setrlimit(RLIMIT_CORE, &zero);
    struct rlimit nof{64, 64};
    setrlimit(RLIMIT_NOFILE, &nof);
    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0);
}

#endif
#ifdef FIDENNE_TEST_HOOKS
// FIDENNE_TEST_WORKER_FAULT names a file with one line "<kind> <part of a path>". While it is there: crash; crash_once (takes
// the file away first); read (every read fails), read_audio (those behind byte 512), read_again (from the second time on that
// this worker is asked for the path).
void worker_fault(const std::string& path) {
    static std::map<std::string, int> asked;
    probe_test_fail_from = -1;
    const char* flag = std::getenv("FIDENNE_TEST_WORKER_FAULT");
    if (!flag) return;
    std::ifstream in(flag);
    std::string kind, part;
    if (!(in >> kind) || !std::getline(in >> std::ws, part) || part.empty() || path.find(part) == std::string::npos) return;
    if (kind == "crash_once") fileops::unlink(flag);
    if (kind == "crash" || kind == "crash_once") fileops::test_crash();
    if (kind == "read" || (kind == "read_again" && ++asked[path] > 1)) probe_test_fail_from = 0;
    if (kind == "read_audio") probe_test_fail_from = 512;
}

void test_hooks(const std::string& path) {
    worker_fault(path);
    auto b = read_file_bounded(path, 1u << 20);
    if (!b) return;
    std::string head(b->begin(), b->begin() + std::min<size_t>(b->size(), 32));
    if (head.rfind("FIDENNE-CRASH-TEST", 0) == 0) { std::raise(SIGSEGV); }
    if (head.rfind("FIDENNE-HANG-TEST", 0) == 0) {
        // A private test marker lets the stop test wait for an actual in-flight read.
        if (const char* mark = std::getenv("FIDENNE_TEST_HANG_READY")) {
            auto flag = read_file_bounded(mark, 32);
            if (flag && std::string(flag->begin(), flag->end()) == "FIDENNE-TEST-WAITING") fileops::unlink(mark);
        }
        for (;;) {
#ifdef _WIN32
        std::this_thread::sleep_for(std::chrono::seconds(1));
#else
        pause();
#endif
    } }
}
#endif

json to_json(const ProbeResult& r) {
    json j;
    j["ok"] = r.ok;
    if (!r.ok) { j["error"] = r.error; return j; }
    j["codec"] = r.codec; j["sample_rate_hz"] = r.sample_rate_hz; j["bit_depth"] = r.bit_depth;
    j["channels"] = r.channels; j["is_lossless"] = r.is_lossless; j["is_dsd"] = r.is_dsd; j["is_float"] = r.is_float;
    j["duration_ms"] = r.duration_ms; j["audio_offset"] = r.audio_offset; j["audio_bytes"] = r.audio_bytes;
    j["block_align"] = r.block_align; j["seek_hint"] = r.mp3_seek; j["content_fp"] = r.content_fp;
    j["title"] = r.title; j["artist"] = r.artist; j["album"] = r.album; j["album_artist"] = r.album_artist;
    j["credits"] = r.credits; j["musicbrainz_id"] = r.musicbrainz_id; j["isrc"] = r.isrc; j["year"] = r.year;
    j["disc_no"] = r.disc_no; j["track_no"] = r.track_no;
    if (!r.art.empty()) {
        auto t = make_thumbs(r.art);
        if (t) {
            Bytes h = sha256(r.art.data(), r.art.size());
            j["art"] = {{"hash", to_hex(h)}, {"mime", r.art_mime}, {"w", t->width}, {"h", t->height},
                        {"t256", base64url(t->jpeg256.data(), t->jpeg256.size())},
                        {"t1024", base64url(t->jpeg1024.data(), t->jpeg1024.size())}};
        }
    }
    return j;
}

} // namespace

int main() {
#ifdef _WIN32
    platform::stdio_binary();
    platform::enter_background_mode();
#else
    limits();
    std::signal(SIGPIPE, SIG_IGN);
#endif
    for (;;) {
        uint8_t lb[4];
        if (!read_full(0, lb, 4)) return 0;
        uint32_t n = uint32_t(lb[0]) << 24 | uint32_t(lb[1]) << 16 | uint32_t(lb[2]) << 8 | lb[3];
        if (n == 0 || n > 4097) return 2;
        std::string path(n, '\0');
        if (!read_full(0, path.data(), n)) return 0;
        // F:/... is a drive path. Its fingerprint request is FF:/...
        const bool fp_only = path[0] == 'F' && !platform::is_absolute_path(path);
        if (fp_only) path.erase(0, 1);
#ifdef FIDENNE_TEST_HOOKS
        test_hooks(path);
#endif
        std::string out = to_json(probe_file(path, !fp_only)).dump(-1, ' ', false, json::error_handler_t::replace);
        uint32_t m = uint32_t(out.size());
        uint8_t ob[4] = {uint8_t(m >> 24), uint8_t(m >> 16), uint8_t(m >> 8), uint8_t(m)};
        if (!write_full(1, ob, 4) || !write_full(1, out.data(), out.size())) return 0;
    }
}
