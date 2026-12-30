// SPDX-License-Identifier: Apache-2.0
// Unit tests for the fcr_* runtime that need no Core: the exact-count rule
// (fcr::Aligner) and the C API's argument checks. tests/fcr_e2e.sh covers the
// rest against a real fidenne-cored.
#include "fcr_align.hpp"
#include "fidenne_core_runtime.h"

#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <utility>
#include <vector>

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

namespace {

// A fake decoder: frame i (from the stream's first frame) carries the value i
// in every channel, given out in chunks; then FCC_ERR_CLOSED, or "again" holes.
struct FakeDecoder {
    uint32_t ch = 2;
    uint64_t frames = 0, next = 0;
    uint32_t chunk = 1000;
    std::deque<int> script;   // 1 = give, 0 = AGAIN once
    uint32_t operator()(float* out, uint32_t max, uint32_t* got) {
        *got = 0;
        if (!script.empty()) { int s = script.front(); script.pop_front(); if (s == 0) return FCC_AGAIN; }
        if (next >= frames) return FCC_ERR_CLOSED;
        uint32_t n = uint32_t(std::min<uint64_t>({uint64_t(max), uint64_t(chunk), frames - next}));
        for (uint32_t i = 0; i < n; ++i) for (uint32_t c = 0; c < ch; ++c) out[size_t(i) * ch + c] = float(next + i);
        next += n;
        *got = n;
        return FCC_OK;
    }
};

struct Run { std::vector<float> first; uint64_t frames = 0; int end = -1; uint64_t zeros = 0; };

Run drain(fcr::Aligner& a, FakeDecoder& d, bool broke = false, uint32_t max = 4096) {
    Run r;
    std::vector<float> buf(size_t(max) * a.channels);
    for (int guard = 0; guard < 100000; ++guard) {
        uint32_t got = 0;
        int st = a.read(buf.data(), max, &got, d, broke);
        for (uint32_t i = 0; i < got; ++i) { r.first.push_back(buf[size_t(i) * a.channels]); if (buf[size_t(i) * a.channels] == 0.f) ++r.zeros; }
        r.frames += got;
        if (st == FCR_CLOSED || st == FCR_ERR_DECODE) { r.end = st; break; }
    }
    return r;
}

void test_plain() {
    FakeDecoder d; d.frames = 44100 * 3;
    auto a = fcr::Aligner::make(2, 44100, 0, 0, d.frames);
    Run r = drain(a, d);
    CHECK(r.end == FCR_CLOSED);
    CHECK(r.frames == d.frames);
    CHECK(r.first[0] == 0.f && r.first[1000] == 1000.f && r.first.back() == float(d.frames - 1));
}

void test_drop_before_place() {
    // Asked for frame 50000, the Core's stream began at 48000 (a FLAC frame boundary).
    FakeDecoder d; d.frames = 100000 - 48000;
    auto a = fcr::Aligner::make(2, 48000, 50000, 48000, 100000);
    Run r = drain(a, d);
    CHECK(r.end == FCR_CLOSED);
    CHECK(r.frames == 50000);
    CHECK(r.first[0] == 2000.f);   // stream frame 2000 = track frame 50000
}

void test_pad_front_when_started_after() {
    FakeDecoder d; d.frames = 100000 - 51000;
    auto a = fcr::Aligner::make(2, 48000, 50000, 51000, 100000);
    Run r = drain(a, d);
    CHECK(r.end == FCR_CLOSED);
    CHECK(r.frames == 50000);
    CHECK(r.first[999] == 0.f && r.first[1000] == 0.f && r.first[1001] == 1.f);
}

void test_short_decoder_padded() {
    // The file's header rounds: 100 frames fewer than declared. Silence to the end.
    FakeDecoder d; d.frames = 44100 * 2 - 100;
    auto a = fcr::Aligner::make(2, 44100, 0, 0, 44100 * 2);
    Run r = drain(a, d);
    CHECK(r.end == FCR_CLOSED);
    CHECK(r.frames == 44100 * 2);
}

void test_long_decoder_cut() {
    FakeDecoder d; d.frames = 44100 * 2 + 5000;
    auto a = fcr::Aligner::make(2, 44100, 0, 0, 44100 * 2);
    Run r = drain(a, d);
    CHECK(r.end == FCR_CLOSED);
    CHECK(r.frames == 44100 * 2);
}

void test_broke_early_fails() {
    // Breaks off with a second left: no silence, the session is damaged.
    FakeDecoder d; d.frames = 44100 * 2;
    auto a = fcr::Aligner::make(2, 44100, 0, 0, 44100 * 3);
    Run r = drain(a, d);
    CHECK(r.end == FCR_ERR_DECODE);
    CHECK(r.frames == 44100 * 2);
}

void test_broke_flag_no_pad() {
    // Even a small shortfall is not padded when the stream itself broke.
    FakeDecoder d; d.frames = 44100 * 2 - 10;
    auto a = fcr::Aligner::make(2, 44100, 0, 0, 44100 * 2);
    Run r = drain(a, d, true);
    CHECK(r.end == FCR_ERR_DECODE);
}

void test_again_holes() {
    FakeDecoder d; d.frames = 10000; d.script = {0, 1, 0, 0, 1};
    auto a = fcr::Aligner::make(1, 44100, 0, 0, 10000);
    Run r = drain(a, d);
    CHECK(r.end == FCR_CLOSED);
    CHECK(r.frames == 10000);
}

void test_drop_spans_reads() {
    // More frames to drop than one read gives: still no false "again".
    FakeDecoder d; d.frames = 200000; d.chunk = 512;
    auto a = fcr::Aligner::make(2, 96000, 20000, 0, 200000);
    std::vector<float> buf(4096 * 2);
    uint32_t got = 0;
    int st = a.read(buf.data(), 4096, &got, d, false);
    CHECK(st == FCR_OK);
    CHECK(got > 0 && buf[0] == 20000.f);
}

void test_api_args() {
    CHECK(fcr_abi_version() == FCR_ABI_VERSION);
    CHECK(fcr_init() == 0);
    char* pem = nullptr;
    CHECK(fcr_key_generate(&pem) == 0 && pem && std::strstr(pem, "BEGIN PRIVATE KEY"));
    char* js = nullptr;
    CHECK(fcr_pair("127.0.0.1", 1, "too-short", pem, nullptr, 500, &js) != 0);
    CHECK(js && std::strstr(js, "bad_code_format"));
    fcr_free(js);
    js = nullptr;
    CHECK(fcr_pair("127.0.0.1", 19420, "ABCD-EFGH-JKMN", "not a key", nullptr, 500, &js) != 0);
    CHECK(js && std::strstr(js, "bad_key"));
    fcr_free(js);
    char* err = nullptr;
    CHECK(fcr_client_open("127.0.0.1", 19420, "short", "d", "t", pem, 500, &err) == nullptr);
    CHECK(err && std::string(err) == "bad_args");
    fcr_free(err);
    err = nullptr;
    // Nothing listens on port 1: a quick, clean failure.
    std::string cid(64, 'a');
    CHECK(fcr_client_open("127.0.0.1", 1, cid.c_str(), "d", "t", pem, 1000, &err) == nullptr);
    CHECK(err && std::string(err) == "connect");
    fcr_free(err);
    err = nullptr;
    fcr_play_info info{};
    CHECK(fcr_play_open("127.0.0.1", 1, cid.c_str(), "ticket", "alac", 0, 0, 0, 500, &info, &err) == nullptr);
    CHECK(err && std::string(err) == "unsupported_codec");
    fcr_free(err);
    js = nullptr;
    CHECK(fcr_client_request(nullptr, "core.info", "{}", 100, &js, nullptr, nullptr) == FCR_ERR);
    CHECK(js && std::strstr(js, "bad_args"));
    fcr_free(js);
    fcr_free(pem);
    float f[4];
    uint32_t got = 7;
    CHECK(fcr_play_read(nullptr, f, 1, &got) == FCR_ERR && got == 0);
    fcr_play_free(nullptr);
    fcr_client_free(nullptr);
}

// ABI 2: server pushes and pairing by approval (argument checks; a Core with events.1 is needed for the rest).
void test_api_args_v2() {
    char* js = reinterpret_cast<char*>(1);
    CHECK(fcr_client_next_event(nullptr, 0, &js) == FCR_ERR && js == nullptr);
    CHECK(fcr_pair_request_open(nullptr, 19420, "pem", nullptr, nullptr, nullptr, 100, &js) == nullptr);
    CHECK(js && std::strstr(js, "bad_args"));
    fcr_free(js);
    js = nullptr;
    CHECK(fcr_pair_request_open("127.0.0.1", 19420, "not a key", nullptr, "n", "windows", 100, &js) == nullptr);
    CHECK(js && std::strstr(js, "bad_key"));
    fcr_free(js);
    js = nullptr;
    char* pem = nullptr;
    CHECK(fcr_key_generate(&pem) == 0);
    // Nothing listens on port 1: a quick, clean failure.
    CHECK(fcr_pair_request_open("127.0.0.1", 1, pem, nullptr, "Desk PC", "windows", 1000, &js) == nullptr);
    CHECK(js && std::strstr(js, "\"paired\":false") && std::strstr(js, "connect"));
    fcr_free(js);
    js = nullptr;
    // Contract v1.1: pair.request needs a name and a platform.
    for (const auto& np : {std::pair<const char*, const char*>{nullptr, "windows"}, {"", "windows"}, {"Desk PC", nullptr}, {"Desk PC", ""}}) {
        CHECK(fcr_pair_request_open("127.0.0.1", 1, pem, nullptr, np.first, np.second, 100, &js) == nullptr);
        CHECK(js && std::strstr(js, "bad_args"));
        fcr_free(js);
        js = nullptr;
    }
    CHECK(fcr_pair_request_wait(nullptr, 10, &js) == FCR_ERR && js && std::strstr(js, "bad_args"));
    fcr_free(js);
    fcr_pair_request_free(nullptr);
    fcr_free(pem);
}

// ABI 3: the pairing UI words (argument checks; the whole behaviour is in fcr-fake-core-tests).
void test_api_args_v3() {
    CHECK(fcr_abi_version() == 3u);
    char* js = reinterpret_cast<char*>(1);
    CHECK(fcr_hello_probe(nullptr, 19420, nullptr, 100, &js) == 1 && js && std::strstr(js, "\"ok\":false") && std::strstr(js, "bad_args"));
    fcr_free(js);
    js = nullptr;
    CHECK(fcr_hello_probe("127.0.0.1", 19420, "short-pin", 100, &js) == 1 && js && std::strstr(js, "bad_args"));
    fcr_free(js);
    js = nullptr;
    // Nothing listens on port 1: a quick, clean failure, and the answer is JSON even with no out pointer given.
    CHECK(fcr_hello_probe("127.0.0.1", 1, nullptr, 1000, &js) == 1 && js && std::strstr(js, "connect"));
    fcr_free(js);
    CHECK(fcr_hello_probe("127.0.0.1", 1, nullptr, 1000, nullptr) == 1);
    char* pem = nullptr;
    CHECK(fcr_key_generate(&pem) == 0);
    // retry_after_sec is in every pair failure, 0 unless the Core said a wait.
    js = nullptr;
    CHECK(fcr_pair("127.0.0.1", 1, "ABCD-EFGH-JKMN", pem, nullptr, 1000, &js) == 1 && js && std::strstr(js, "\"retry_after_sec\":0"));
    fcr_free(js);
    js = nullptr;
    CHECK(fcr_pair_ex("127.0.0.1", 1, "ABCD-EFGH-JKMN", pem, nullptr, "Desk PC", "windows", 1000, &js) == 1 && js && std::strstr(js, "connect") &&
          std::strstr(js, "\"retry_after_sec\":0"));
    fcr_free(js);
    js = nullptr;
    CHECK(fcr_pair_ex("127.0.0.1", 1, "ABCD-EFGH-JKMN", pem, nullptr, "bad\x01name", "windows", 1000, &js) == 1 && js && std::strstr(js, "bad_args"));
    fcr_free(js);
    js = nullptr;
    CHECK(fcr_pair_ex("127.0.0.1", 1, "ABCD-EFGH-JKMN", pem, nullptr, "Desk PC", "beos", 1000, &js) == 1 && js && std::strstr(js, "bad_args"));
    fcr_free(js);
    fcr_free(pem);
}

} // namespace

int main() {
    test_plain();
    test_drop_before_place();
    test_pad_front_when_started_after();
    test_short_decoder_padded();
    test_long_decoder_cut();
    test_broke_early_fails();
    test_broke_flag_no_pad();
    test_again_holes();
    test_drop_spans_reads();
    test_api_args();
    test_api_args_v2();
    test_api_args_v3();
    std::printf("fcr unit: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
