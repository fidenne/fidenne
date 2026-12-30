// SPDX-License-Identifier: GPL-3.0-only
#include "diag.hpp"
#include "common/log.hpp"
#include "common/util.hpp"

#include <cstdio>
#include <cstring>
#include <zlib.h>
#include "platform/files.hpp"
#ifndef _WIN32
#include <sys/utsname.h>
#endif

namespace fidenne {

namespace {
void octal(char* dst, size_t n, uint64_t v) { std::snprintf(dst, n, "%0*llo", int(n - 1), static_cast<unsigned long long>(v)); }
}

std::string make_tar_gz(const std::vector<TarEntry>& entries) {
    std::string tar;
    int64_t mtime = now_unix_sec();
    for (auto& e : entries) {
        char h[512];
        std::memset(h, 0, sizeof h);
        std::strncpy(h, e.name.c_str(), 99);
        octal(h + 100, 8, 0644); octal(h + 108, 8, 0); octal(h + 116, 8, 0);
        octal(h + 124, 12, e.data.size()); octal(h + 136, 12, uint64_t(mtime));
        std::memset(h + 148, ' ', 8);
        h[156] = '0';
        std::memcpy(h + 257, "ustar", 6);
        std::memcpy(h + 263, "00", 2);
        unsigned sum = 0;
        for (unsigned char c : h) sum += c;
        std::snprintf(h + 148, 8, "%06o", sum);
        h[155] = ' ';
        tar.append(h, 512);
        tar += e.data;
        tar.append((512 - e.data.size() % 512) % 512, '\0');
    }
    tar.append(1024, '\0');
    z_stream z{};
    if (deflateInit2(&z, 6, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) return {};
    std::string out(deflateBound(&z, uLong(tar.size())) + 64, '\0');
    z.next_in = reinterpret_cast<Bytef*>(tar.data());
    z.avail_in = uInt(tar.size());
    z.next_out = reinterpret_cast<Bytef*>(out.data());
    z.avail_out = uInt(out.size());
    int rc = deflate(&z, Z_FINISH);
    out.resize(z.total_out);
    deflateEnd(&z);
    return rc == Z_STREAM_END ? out : std::string();
}

json diagnostic_status(json st) {
    st.erase("addresses");   // local status alias of server.bindings[].ip
    if (st.contains("server") && st["server"].contains("bindings"))
        for (auto& b : st["server"]["bindings"]) b.erase("ip");   // addresses stay out of the bundle
    if (st.contains("roots"))
        for (auto& r : st["roots"]) r.erase("path");               // folder names stay out too (FR-DIAG-06)
    return st;
}

std::string export_diag_bundle(Core& core, const json& status) {
    std::vector<TarEntry> e;
    utsname u{};
    uname(&u);
    json ver = {{"version", kVersion}, {"protocol", kProtocolControl}, {"arch", u.machine}, {"kernel", u.release},
                {"generated_at", now_unix_sec()}, {"library_schema", kLibrarySchemaVersion}};
    e.push_back({"version.json", ver.dump(2)});
    const Config& c = core.cfg;
    // Settings without secrets or paths (music roots are counted, not listed).
    const LiveSettings& lv = core.live;   // admin settings may have changed since start (C-03)
    json cfg = {{"serve_enabled", c.serve_enabled}, {"bind_mode", lv.bind() == BindMode::LanOnly ? "lan_only" : "lan_and_tailscale"},
                {"port", c.port}, {"max_streams", lv.streams()}, {"max_transcodes", lv.transcodes()},
                {"max_control_sessions", c.max_control_sessions}, {"art_cache_mb", lv.art_cache_mb.load()}, {"iface_poll_sec", c.iface_poll_sec},
                {"rescan_interval_min", lv.rescan_interval_min.load()}, {"music_root_count", c.music_roots.size()}, {"host_type", c.host_type}};
    e.push_back({"config.json", cfg.dump(2)});
    json st = diagnostic_status(status);
    e.push_back({"status.json", st.dump(2)});
    e.push_back({"last_error.txt", log::last_error_line() + "\n"});
    for (const char* n : {"core.log.1", "core.log"}) {
        auto b = read_file_bounded(c.log_dir() + "/" + n, 10u << 20);
        if (!b) continue;
        size_t keep = std::min<size_t>(b->size(), 2u << 20);
        e.push_back({std::string("logs/") + n, std::string(b->end() - long(keep), b->end())});
    }
    std::string gz = make_tar_gz(e);
    if (gz.empty()) return {};
    mkdirs(c.diag_dir(), 0700);
    char name[64];
    std::snprintf(name, sizeof name, "/fidenne-diag-%lld.tar.gz", static_cast<long long>(now_unix_sec()));
    std::string path = c.diag_dir() + name;
    if (!write_file_atomic(path, reinterpret_cast<const uint8_t*>(gz.data()), gz.size(), 0600)) return {};
    log::info("diag_exported", {{"bytes", int64_t(gz.size())}});
    return path;
}

} // namespace fidenne
