// SPDX-License-Identifier: Apache-2.0
// Fuzzes the in-house tag and format parser (FLAC, ID3, MP3, WAV/RF64, AIFF,
// MP4, DSF, DFF). In production it runs inside the sandboxed scan worker, but a
// crash there still marks good files corrupt, so it must hold on any input.
#include "library/probe.hpp"
#include <cstdio>
#include <cstdlib>
#include <string>
#ifdef _WIN32
#include "platform/fspath.hpp"
#include <process.h>
#else
#include <unistd.h>
#endif

namespace {
const std::string& work_file() {
    static std::string path = [] {
#ifdef _WIN32
        return fidenne::platform::temp_dir() + "/fidenne-fuzz-probe-" + std::to_string(_getpid());
#else
        char tmpl[] = "/tmp/fidenne-fuzz-probe-XXXXXX";
        const char* d = ::mkdtemp(tmpl);
        if (!d) std::abort();
        return std::string(d) + "/input";
#endif
    }();
    return path;
}
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const std::string& p = work_file();
#ifdef _WIN32
    if (!fidenne::platform::write_file_atomic(p, data, size, 0600)) std::abort();
    fidenne::probe_file(p);
    fidenne::platform::remove_file(p);
#else
    FILE* f = std::fopen(p.c_str(), "wb");
    if (!f) return 0;
    if (size) std::fwrite(data, 1, size, f);
    std::fclose(f);
    fidenne::probe_file(p);
#endif
    return 0;
}
