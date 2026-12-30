// SPDX-License-Identifier: Apache-2.0
// Run only with the private test config and serving disabled.
#include "library/scanner.hpp"
#include "platform/fspath.hpp"
#include "platform/files.hpp"
#include "platform/ipc.hpp"
#include "platform/proc.hpp"
#include "platform/signal.hpp"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <tlhelp32.h>
#include <winioctl.h>
#include <FLAC/stream_decoder.h>
#include <FLAC/stream_encoder.h>
#include "dr_wav.h"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

using namespace fidenne;
namespace pf = fidenne::platform;

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "Failed at %d: %s\n", __LINE__, #x); return 1; } } while (0)

static bool wav(const std::string& path, int salt = 0) {
    uint32_t frames = 2205 + uint32_t(salt) * 4, data = frames * 4, riff = 36 + data;
    std::string h;
    auto le32 = [&](uint32_t v) { for (int i = 0; i < 4; ++i) h.push_back(char(v >> (8 * i))); };
    auto le16 = [&](uint16_t v) { h.push_back(char(v)); h.push_back(char(v >> 8)); };
    h += "RIFF"; le32(riff); h += "WAVEfmt "; le32(16); le16(1); le16(2); le32(44100); le32(44100 * 4); le16(4); le16(16);
    h += "data"; le32(data);
    h.resize(h.size() + data);
    return pf::write_file_atomic(path, reinterpret_cast<const uint8_t*>(h.data()), h.size(), 0600);
}

static bool command(const std::string& exe, std::vector<std::string> args) {
    auto proc = pf::Process::spawn({exe, args});
    int code = -1;
    return proc && proc->wait(5000, &code) && code == 0;
}

static int stop_daemon(pf::Process& daemon) {
    std::wstring event;
    CHECK(pf::widen(pf::stop_event_name(daemon.pid()), event));
    HANDLE stop = OpenEventW(EVENT_MODIFY_STATE, FALSE, event.c_str());
    CHECK(stop);
    int64_t start = pf::mono_now_ms();
    BOOL signalled = SetEvent(stop);
    CloseHandle(stop);
    int code = -1;
    CHECK(signalled && daemon.wait(4500, &code) && code == 0);
    int64_t elapsed = pf::mono_now_ms() - start;
    std::printf("daemon stop: %lld ms\n", static_cast<long long>(elapsed));
    CHECK(elapsed <= 4500);
    return 0;
}

static bool admin_call(const std::string& endpoint, const std::string& request, nlohmann::json& reply, int timeout_ms = 5000) {
    auto pipe = pf::ipc_connect(endpoint, 100);
    if (!pipe) return false;
    const std::string line_in = request + "\n";
    std::string line;
    if (!pipe->write_all(line_in.data(), line_in.size(), timeout_ms) || !pipe->read_line(line, 1 << 20, timeout_ms)) return false;
    reply = nlohmann::json::parse(line, nullptr, false);
    return !reply.is_discarded();
}

static bool daemon_status(const std::string& endpoint, nlohmann::json& status) {
    if (!admin_call(endpoint, "{\"cmd\":\"status\"}", status)) return false;
    return status.is_object() && status.value("ok", false) && !status.value("serve_enabled", true);
}

static bool read_process_line(pf::Process& p, std::string& out, int timeout_ms) {
    out.clear();
    const int64_t deadline = pf::mono_now_ms() + timeout_ms;
    for (;;) {
        char c = 0;
        if (p.read_exact(&c, 1, deadline) != pf::IoResult::Ok) return false;
        if (c == '\n') return true;
        out.push_back(c);
        if (out.size() > 65536) return false;
    }
}

static bool wait_ready(pf::Process& daemon, const std::string& endpoint, nlohmann::json& status, bool indexed) {
    for (int i = 0; i < 150; ++i) {
        if (daemon.wait(100)) return false;
        if (!daemon_status(endpoint, status)) continue;
        if (!indexed) return true;
        if (!status.contains("roots") || !status["roots"].is_array() || status["roots"].size() != 1) continue;
        if (!status["roots"][0].is_object() || status["roots"][0].value("tracks", 0) != 1) continue;
        if (!status.contains("scanner") || !status["scanner"].is_object() || status["scanner"].value("scanning", true)) continue;
        return true;
    }
    return false;
}

static bool stop_daemon(pf::Process& daemon, int64_t pid) {
    std::wstring event;
    if (!pf::widen(pf::stop_event_name(pid), event)) return false;
    HANDLE stop = OpenEventW(EVENT_MODIFY_STATE, FALSE, event.c_str());
    if (!stop) return false;
    BOOL signalled = SetEvent(stop);
    CloseHandle(stop);
    int code = -1;
    return signalled && daemon.wait(4500, &code) && code == 0;
}

static bool read_text(const std::string& path, std::string& out, size_t max = 1u << 20) {
    auto bytes = pf::read_file_bounded(path, max);
    if (!bytes) return false;
    out.assign(bytes->begin(), bytes->end());
    return true;
}

static bool file_names(const std::string& dir, std::vector<std::string>& out) {
    out.clear();
    std::vector<pf::DirEntry> entries;
    if (!pf::list_dir(dir, entries)) return false;
    for (auto& e : entries) out.push_back(e.name);
    std::sort(out.begin(), out.end());
    return true;
}

static bool file_identity(const std::string& path, BY_HANDLE_FILE_INFORMATION& out) {
    HANDLE h = CreateFileW(pf::win_path(path).c_str(), FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool ok = GetFileInformationByHandle(h, &out) != 0;
    CloseHandle(h);
    return ok;
}

static bool same_identity(const BY_HANDLE_FILE_INFORMATION& a, const BY_HANDLE_FILE_INFORMATION& b) {
    return a.dwVolumeSerialNumber == b.dwVolumeSerialNumber &&
           a.nFileIndexHigh == b.nFileIndexHigh && a.nFileIndexLow == b.nFileIndexLow &&
           a.nFileSizeHigh == b.nFileSizeHigh && a.nFileSizeLow == b.nFileSizeLow &&
           a.ftLastWriteTime.dwHighDateTime == b.ftLastWriteTime.dwHighDateTime &&
           a.ftLastWriteTime.dwLowDateTime == b.ftLastWriteTime.dwLowDateTime;
}

static bool append_fill(const std::string& path, size_t bytes) {
    FILE* f = pf::fopen_utf8(path, "ab");
    if (!f) return false;
    const std::string chunk(64 * 1024, 'f');
    size_t left = bytes;
    bool ok = true;
    while (ok && left > 0) {
        size_t n = std::min(left, chunk.size());
        ok = std::fwrite(chunk.data(), 1, n, f) == n;
        left -= n;
    }
    if (std::fflush(f) != 0) ok = false;
    if (std::fclose(f) != 0) ok = false;
    return ok;
}

static int two_case(const std::string& bin, const std::string& cfg) {
    const std::string daemon_exe = bin + "fidenne-cored.exe";
    CHECK(!bin.empty() && pf::is_absolute_path(daemon_exe));
    CHECK(!pf::exists(cfg) && pf::mkdirs(cfg, 0700));
    CHECK(pf::private_to_user(cfg));
    const std::string settings_path = cfg + "/settings.json";
    const std::string settings_text =
        "{\n"
        "  \"version\": 1,\n"
        "  \"max_streams\": 7,\n"
        "  \"max_transcodes\": 3,\n"
        "  \"rescan_interval_min\": 0,\n"
        "  \"art_cache_mb\": 64\n"
        "}\n";
    CHECK(pf::write_file_atomic(settings_path, reinterpret_cast<const uint8_t*>(settings_text.data()), settings_text.size(), 0600));
    CHECK(pf::private_to_user(settings_path));
    auto cfg8 = pf::narrow(pf::win_path(cfg));
    CHECK(cfg8);
    const std::string endpoint = pf::admin_endpoint(*cfg8);

    auto first = pf::Process::spawn({daemon_exe, {}});
    CHECK(first);
    nlohmann::json status;
    CHECK(wait_ready(*first, endpoint, status, true));
    const std::string core_id = status.value("core_id", std::string());
    CHECK(!core_id.empty());
    Sleep(250);   // let the initial scan's final log line land before snapshotting synthetic logs

    std::string settings_before;
    BY_HANDLE_FILE_INFORMATION settings_id_before{};
    CHECK(read_text(settings_path, settings_before));
    CHECK(settings_before == settings_text);
    CHECK(file_identity(settings_path, settings_id_before));

    const std::string log_dir = cfg + "/logs";
    CHECK(pf::exists(log_dir) && pf::private_to_user(log_dir));
    for (int i = 1; i <= 4; ++i) {
        const std::string name = "core.log." + std::to_string(i);
        const std::string text = "synthetic rotated log " + std::to_string(i) + "\n";
        const std::string path = log_dir + "/" + name;
        CHECK(pf::write_file_atomic(path, reinterpret_cast<const uint8_t*>(text.data()), text.size(), 0600));
        CHECK(pf::private_to_user(path));
    }
    const std::string core_log = log_dir + "/core.log";
    CHECK(pf::exists(core_log));
    CHECK(append_fill(core_log, (10u << 20) + (64u << 10)));
    auto core_log_info = pf::stat_path(core_log);
    CHECK(core_log_info && core_log_info->is_regular && core_log_info->size > (10u << 20));

    std::vector<std::string> log_names_before;
    CHECK(file_names(log_dir, log_names_before));
    std::vector<std::string> log_text_before;
    log_text_before.reserve(log_names_before.size());
    for (const auto& name : log_names_before) {
        std::string text;
        CHECK(read_text(log_dir + "/" + name, text, 16u << 20));
        log_text_before.push_back(std::move(text));
    }

    auto second = pf::Process::spawn({daemon_exe, {}});
    CHECK(second);
    int second_code = -1;
    CHECK(second->wait(5000, &second_code));
    CHECK(second_code == 5);
    second.reset();

    nlohmann::json status_after;
    CHECK(daemon_status(endpoint, status_after));
    CHECK(status_after.value("core_id", std::string()) == core_id);

    std::string settings_after;
    BY_HANDLE_FILE_INFORMATION settings_id_after{};
    CHECK(read_text(settings_path, settings_after));
    CHECK(settings_after == settings_before);
    CHECK(file_identity(settings_path, settings_id_after) && same_identity(settings_id_before, settings_id_after));
    CHECK(pf::private_to_user(settings_path));

    std::vector<std::string> log_names_after;
    CHECK(file_names(log_dir, log_names_after));
    CHECK(log_names_after == log_names_before);
    for (size_t i = 0; i < log_names_before.size(); ++i) {
        std::string text;
        CHECK(read_text(log_dir + "/" + log_names_before[i], text, 16u << 20));
        CHECK(text == log_text_before[i]);
    }

    CHECK(stop_daemon(*first, first->pid()));
    first.reset();
    CHECK(!pf::ipc_connect(endpoint, 100));

    auto restarted = pf::Process::spawn({daemon_exe, {}});
    CHECK(restarted);
    nlohmann::json restarted_status;
    CHECK(wait_ready(*restarted, endpoint, restarted_status, false));
    CHECK(restarted_status.value("core_id", std::string()) == core_id);
    nlohmann::json settings_reply;
    CHECK(admin_call(endpoint, "{\"cmd\":\"settings.get\",\"keys\":[\"max_streams\"]}", settings_reply));
    CHECK(settings_reply.is_object() && settings_reply.value("ok", false) &&
          settings_reply.contains("values") && settings_reply["values"].is_object() &&
          settings_reply["values"].contains("max_streams") && settings_reply["values"]["max_streams"].is_object() &&
          settings_reply["values"]["max_streams"].value("value", 0) == 7);
    CHECK(stop_daemon(*restarted, restarted->pid()));
    restarted.reset();
    CHECK(!pf::ipc_connect(endpoint, 100));
    return 0;
}

struct HandleBox {
    HANDLE h = nullptr;
    HandleBox() = default;
    explicit HandleBox(HANDLE x) : h(x) {}
    HandleBox(const HandleBox&) = delete;
    HandleBox& operator=(const HandleBox&) = delete;
    ~HandleBox() { reset(); }
    void reset(HANDLE x = nullptr) {
        if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
        h = x;
    }
    HANDLE release() {
        HANDLE x = h;
        h = nullptr;
        return x;
    }
    bool valid() const { return h && h != INVALID_HANDLE_VALUE; }
};

static bool reply_ok(const nlohmann::json& j, bool want) {
    return j.is_object() && j.contains("ok") && j["ok"].is_boolean() && j["ok"].get<bool>() == want;
}

static bool status_has_tracks(const nlohmann::json& st, int64_t expected) {
    if (!reply_ok(st, true)) return false;
    if (!st.contains("roots") || !st["roots"].is_array() || st["roots"].size() != 1) return false;
    const auto& root = st["roots"][0];
    if (!root.is_object() || !root.contains("tracks") || !root["tracks"].is_number_integer()) return false;
    return root["tracks"].get<int64_t>() == expected;
}

static bool wait_ready_tracks(pf::Process& daemon, const std::string& endpoint, nlohmann::json& status, int64_t tracks) {
    for (int i = 0; i < 250; ++i) {
        if (daemon.wait(100)) return false;
        nlohmann::json st;
        if (!admin_call(endpoint, "{\"cmd\":\"status\"}", st)) continue;
        if (!status_has_tracks(st, tracks)) continue;
        if (!st.contains("scanner") || !st["scanner"].is_object()) continue;
        const auto& sc = st["scanner"];
        if (!sc.contains("scanning") || !sc["scanning"].is_boolean()) continue;
        if (sc["scanning"].get<bool>()) continue;
        status = std::move(st);
        return true;
    }
    return false;
}

static bool find_child_worker(DWORD parent_pid, DWORD& worker_pid) {
    HandleBox snap(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    if (!snap.valid()) return false;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (!Process32FirstW(snap.h, &pe)) return false;
    do {
        if (pe.th32ParentProcessID == parent_pid && _wcsicmp(pe.szExeFile, L"fidenne-scan-worker.exe") == 0) {
            worker_pid = pe.th32ProcessID;
            return true;
        }
    } while (Process32NextW(snap.h, &pe));
    return false;
}

static bool process_has_tcp_socket(DWORD pid, bool& found) {
    found = false;
    const DWORD families[2] = {AF_INET, AF_INET6};
    for (DWORD family : families) {
        DWORD size = 0;
        DWORD rc = GetExtendedTcpTable(nullptr, &size, FALSE, family, TCP_TABLE_OWNER_PID_ALL, 0);
        if (rc == ERROR_NO_DATA) continue;
        if (rc != ERROR_INSUFFICIENT_BUFFER && rc != ERROR_SUCCESS) return false;
        if (size == 0) continue;
        bool ok = false;
        for (int attempt = 0; attempt < 4 && !ok; ++attempt) {
            std::vector<uint8_t> buf(size);
            DWORD need = size;
            rc = GetExtendedTcpTable(buf.data(), &need, FALSE, family, TCP_TABLE_OWNER_PID_ALL, 0);
            if (rc == ERROR_INSUFFICIENT_BUFFER) { size = need; continue; }
            if (rc == ERROR_NO_DATA) { ok = true; break; }
            if (rc != ERROR_SUCCESS) return false;
            if (family == AF_INET) {
                const auto* table = reinterpret_cast<const MIB_TCPTABLE_OWNER_PID*>(buf.data());
                for (DWORD i = 0; i < table->dwNumEntries; ++i)
                    if (table->table[i].dwOwningPid == pid) { found = true; return true; }
            } else {
                const auto* table = reinterpret_cast<const MIB_TCP6TABLE_OWNER_PID*>(buf.data());
                for (DWORD i = 0; i < table->dwNumEntries; ++i)
                    if (table->table[i].dwOwningPid == pid) { found = true; return true; }
            }
            ok = true;
        }
        if (!ok) return false;
    }
    return true;
}

static FLAC__StreamEncoderWriteStatus flac_encode_write(const FLAC__StreamEncoder*, const FLAC__byte buffer[], size_t bytes,
                                                        uint32_t, uint32_t, void* client) {
    static_cast<std::string*>(client)->append(reinterpret_cast<const char*>(buffer), bytes);
    return FLAC__STREAM_ENCODER_WRITE_STATUS_OK;
}

static bool make_flac_file(std::string& out) {
    out.clear();
    FLAC__StreamEncoder* enc = FLAC__stream_encoder_new();
    if (!enc) return false;
    const uint32_t rate = 44100, channels = 2, frames = 4410;
    bool ok = FLAC__stream_encoder_set_channels(enc, channels) &&
              FLAC__stream_encoder_set_bits_per_sample(enc, 16) &&
              FLAC__stream_encoder_set_sample_rate(enc, rate) &&
              FLAC__stream_encoder_set_total_samples_estimate(enc, frames);
    if (ok) ok = FLAC__stream_encoder_init_stream(enc, flac_encode_write, nullptr, nullptr, nullptr, &out) ==
                 FLAC__STREAM_ENCODER_INIT_STATUS_OK;
    if (!ok) { FLAC__stream_encoder_delete(enc); return false; }
    std::vector<FLAC__int32> pcm(size_t(frames) * channels);
    for (uint32_t i = 0; i < frames; ++i)
        for (uint32_t c = 0; c < channels; ++c)
            pcm[size_t(i) * channels + c] = FLAC__int32((int64_t(i) * 97 + int64_t(c) * 1000) % 12000 - 6000);
    ok = FLAC__stream_encoder_process_interleaved(enc, pcm.data(), frames) != 0;
    if (!FLAC__stream_encoder_finish(enc)) ok = false;
    FLAC__stream_encoder_delete(enc);
    return ok && !out.empty();
}

struct FlacDecodeCount { unsigned frames = 0; };

static FLAC__StreamDecoderWriteStatus flac_decode_write(const FLAC__StreamDecoder*, const FLAC__Frame* frame,
                                                        const FLAC__int32* const[], void* client) {
    static_cast<FlacDecodeCount*>(client)->frames += frame->header.blocksize;
    return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
}
static void flac_decode_metadata(const FLAC__StreamDecoder*, const FLAC__StreamMetadata*, void*) {}
static void flac_decode_error(const FLAC__StreamDecoder*, FLAC__StreamDecoderErrorStatus, void*) {}

static bool flac_playable(const std::string& path, unsigned& frames) {
    frames = 0;
    auto path8 = pf::narrow(pf::win_path(path));
    if (!path8 || path8->empty()) return false;
    FLAC__StreamDecoder* dec = FLAC__stream_decoder_new();
    if (!dec) return false;
    FlacDecodeCount count;
    bool ok = FLAC__stream_decoder_init_file(dec, path8->c_str(), flac_decode_write, flac_decode_metadata, flac_decode_error, &count) ==
              FLAC__STREAM_DECODER_INIT_STATUS_OK;
    if (ok) ok = FLAC__stream_decoder_process_until_end_of_metadata(dec) != 0;
    if (ok) ok = FLAC__stream_decoder_process_until_end_of_stream(dec) != 0;
    FLAC__stream_decoder_finish(dec);
    FLAC__stream_decoder_delete(dec);
    frames = count.frames;
    return ok && count.frames > 0;
}

static bool wav_playable(const std::string& path) {
    drwav w;
    if (!drwav_init_file_w(&w, pf::win_path(path).c_str(), nullptr)) return false;
    bool ok = w.channels == 2 && w.sampleRate == 44100 && w.bitsPerSample == 16;
    drwav_int16 pcm[256];
    drwav_uint64 got = drwav_read_pcm_frames_s16(&w, 128, pcm);
    ok = ok && got > 0;
    drwav_uninit(&w);
    return ok;
}

static void remove_tree_extended(const std::wstring& extended) {
    if (extended.empty()) return;
    std::error_code ec;
    std::filesystem::remove_all(std::filesystem::path(extended), ec);
}

struct MountPointReparseLocal {
    ULONG ReparseTag;
    USHORT ReparseDataLength;
    USHORT Reserved;
    USHORT SubstituteNameOffset;
    USHORT SubstituteNameLength;
    USHORT PrintNameOffset;
    USHORT PrintNameLength;
    WCHAR PathBuffer[1];
};

static int kill_case(const std::string& bin, const std::string& cfg, const std::string& music) {
    const std::string daemon_exe = bin + "fidenne-cored.exe";
    CHECK(!bin.empty() && pf::is_absolute_path(daemon_exe));
    auto cfg8 = pf::narrow(pf::win_path(cfg));
    CHECK(cfg8);
    const std::string endpoint = pf::admin_endpoint(*cfg8);
    for (int i = 1; i <= 4; ++i) CHECK(wav(music + "/scan-" + std::to_string(i) + ".wav", i));
    constexpr int64_t kExpectedTracks = 5;
#ifdef FIDENNE_TEST_HOOKS
    const std::string hang = music + "/stalled.wav";
    const std::string hang_data = "FIDENNE-HANG-TEST";
    CHECK(pf::write_file_atomic(hang, reinterpret_cast<const uint8_t*>(hang_data.data()), hang_data.size(), 0600));
#endif
    auto daemon = pf::Process::spawn({daemon_exe, {}});
    CHECK(daemon);
    DWORD worker_pid = 0;
    HandleBox worker_handle;
    const int64_t worker_deadline = pf::mono_now_ms() + 10000;
    while (pf::mono_now_ms() < worker_deadline) {
        CHECK(!daemon->wait(0));
        DWORD found = 0;
        if (find_child_worker(DWORD(daemon->pid()), found)) {
            HandleBox h(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, found));
            if (h.valid() && WaitForSingleObject(h.h, 0) == WAIT_TIMEOUT) {
                worker_pid = found;
                worker_handle.reset(h.release());
                break;
            }
        }
        Sleep(10);
    }
    CHECK(worker_pid != 0);
    HandleBox daemon_kill(OpenProcess(PROCESS_TERMINATE, FALSE, DWORD(daemon->pid())));
    CHECK(daemon_kill.valid());
    const int64_t kill_start = pf::mono_now_ms();
    CHECK(TerminateProcess(daemon_kill.h, 137) != 0);
    int daemon_code = 0;
    CHECK(daemon->wait(5000, &daemon_code));
    const DWORD worker_wait = WaitForSingleObject(worker_handle.h, 2000);
    const int64_t worker_elapsed = pf::mono_now_ms() - kill_start;
    CHECK(worker_wait == WAIT_OBJECT_0);
    CHECK(worker_elapsed <= 2000);
    CHECK(!pf::process_alive(static_cast<int64_t>(worker_pid)));
    std::printf("daemon kill -> worker gone: %lld ms\n", static_cast<long long>(worker_elapsed));
    worker_handle.reset();
    daemon_kill.reset();
    daemon.reset();
#ifdef FIDENNE_TEST_HOOKS
    CHECK(pf::remove_file(hang));
#endif
    auto restarted = pf::Process::spawn({daemon_exe, {}});
    CHECK(restarted);
    nlohmann::json status;
    CHECK(wait_ready_tracks(*restarted, endpoint, status, kExpectedTracks));
    CHECK(reply_ok(status, true));
    CHECK(stop_daemon(*restarted, restarted->pid()));
    restarted.reset();
    CHECK(!pf::ipc_connect(endpoint, 100));
    return 0;
}

static int pipe_case(const std::string& bin, const std::string& cfg) {
    const std::string daemon_exe = bin + "fidenne-cored.exe";
    CHECK(!bin.empty() && pf::is_absolute_path(daemon_exe));
    auto cfg8 = pf::narrow(pf::win_path(cfg));
    CHECK(cfg8);
    const std::string endpoint = pf::admin_endpoint(*cfg8);
    auto daemon = pf::Process::spawn({daemon_exe, {}});
    CHECK(daemon);
    nlohmann::json ready;
    CHECK(wait_ready(*daemon, endpoint, ready, true));
    {
        auto first = pf::ipc_connect(endpoint, 1000);
        CHECK(first);
        const std::string payload(200000, 'a');
        const int64_t start = pf::mono_now_ms();
        const bool wrote = first->write_all(payload.data(), payload.size(), 4000);
        bool closed = !wrote;
        if (!closed) {
            char buf[64];
            size_t got = 0;
            const auto r = first->read_some(buf, sizeof buf, &got, 1000);
            closed = r == pf::IoResult::Eof || r == pf::IoResult::Error;
        }
        CHECK(pf::mono_now_ms() - start <= 5000);
        CHECK(closed);
    }
    {
        auto second = pf::ipc_connect(endpoint, 1000);
        CHECK(second);
        const std::string req = "{\"cmd\":5}\n";
        CHECK(second->write_all(req.data(), req.size(), 1000));
        std::string line;
        CHECK(second->read_line(line, 1 << 20, 3000));
        auto reply = nlohmann::json::parse(line, nullptr, false);
        CHECK(reply_ok(reply, false));
    }
    {
        auto third = pf::ipc_connect(endpoint, 1000);
        CHECK(third);
        const std::string req = "{\"cmd\":\"status\"}\n";
        CHECK(third->write_all(req.data(), req.size(), 1000));
        std::string line;
        CHECK(third->read_line(line, 1 << 20, 3000));
        auto reply = nlohmann::json::parse(line, nullptr, false);
        CHECK(reply_ok(reply, true));
    }
    CHECK(stop_daemon(*daemon, daemon->pid()));
    daemon.reset();
    CHECK(!pf::ipc_connect(endpoint, 100));
    return 0;
}

static int paths_case(const std::string& bin, const std::string& dir, const std::string& cfg) {
    const std::string daemon_exe = bin + "fidenne-cored.exe";
    CHECK(!bin.empty() && pf::is_absolute_path(daemon_exe));
    auto cfg8 = pf::narrow(pf::win_path(cfg));
    CHECK(cfg8);
    const std::string endpoint = pf::admin_endpoint(*cfg8);

    const std::string base = dir + "/paths-music";
    const std::string root_plain = base + "/" + std::string(140, 'p') + "/" + std::string(120, 'q') +
                                   "/\uC74C\uC545 \U0001F3B5/dot.";
    const std::string root = "\\\\?\\" + root_plain;
    const std::string outside = dir + "/paths-outside";
    const std::string junction = root + "/junction";
    const std::string wav_song = root + "/\uC74C\uC545 \U0001F3B5.wav";
    const std::string flac_song = root + "/\uB178\uB798 \U0001F3B6.flac";
    const std::string outside_song = outside + "/outside-song.wav";

    std::wstring root_plain_w;
    CHECK(pf::widen(root_plain, root_plain_w));
    CHECK(root_plain_w.size() > 260);

    struct PathsCleanup {
        std::wstring junction_w, root_w, base_w, outside_w;
        ~PathsCleanup() {
            if (!junction_w.empty()) RemoveDirectoryW(junction_w.c_str());
            remove_tree_extended(root_w);
            remove_tree_extended(base_w);
            remove_tree_extended(outside_w);
        }
    } cleanup{pf::win_path(junction), pf::win_path(root), pf::win_path(base), pf::win_path(outside)};

    CHECK(pf::mkdirs(outside, 0700));
    CHECK(wav(outside_song, 7));
    CHECK(pf::mkdirs(root, 0700));
    CHECK(wav(wav_song, 3));
    std::string flac_data;
    CHECK(make_flac_file(flac_data));
    CHECK(pf::write_file_atomic(flac_song, reinterpret_cast<const uint8_t*>(flac_data.data()), flac_data.size(), 0600));

    CHECK(pf::mkdirs(junction, 0700));
    std::wstring target_w = pf::win_path(outside);
    if (target_w.rfind(L"\\\\?\\", 0) == 0) target_w.erase(0, 4);
    const std::wstring substitute = L"\\??\\" + target_w;
    const std::wstring print = target_w;
    const size_t sub_len = substitute.size() * sizeof(WCHAR);
    const size_t print_len = print.size() * sizeof(WCHAR);
    const size_t sub_alloc = (substitute.size() + 1) * sizeof(WCHAR);
    const size_t print_alloc = (print.size() + 1) * sizeof(WCHAR);
    const size_t header_bytes = offsetof(MountPointReparseLocal, PathBuffer);
    std::vector<uint8_t> reparse(header_bytes + sub_alloc + print_alloc, 0);
    auto* r = reinterpret_cast<MountPointReparseLocal*>(reparse.data());
    r->ReparseTag = IO_REPARSE_TAG_MOUNT_POINT;
    r->ReparseDataLength = USHORT(header_bytes - 8 + sub_alloc + print_alloc);
    r->Reserved = 0;
    r->SubstituteNameOffset = 0;
    r->SubstituteNameLength = USHORT(sub_len);
    r->PrintNameOffset = USHORT(sub_alloc);
    r->PrintNameLength = USHORT(print_len);
    std::memcpy(reparse.data() + header_bytes, substitute.c_str(), sub_alloc);
    std::memcpy(reparse.data() + header_bytes + sub_alloc, print.c_str(), print_alloc);
    {
        HandleBox jh(CreateFileW(pf::win_path(junction).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                 FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        CHECK(jh.valid());
        DWORD returned = 0;
        CHECK(DeviceIoControl(jh.h, FSCTL_SET_REPARSE_POINT, reparse.data(), DWORD(reparse.size()),
                              nullptr, 0, &returned, nullptr) != 0);
    }
    auto ji = pf::stat_path(junction, false);
    CHECK(ji && ji->is_link);
    CHECK(pf::exists(junction + "/outside-song.wav"));

    std::wstring root_w = pf::win_path(root);
    CHECK(!root_w.empty());
    CHECK(SetEnvironmentVariableW(L"FIDENNE_MUSIC_ROOTS", root_w.c_str()));

    auto daemon = pf::Process::spawn({daemon_exe, {}});
    CHECK(daemon);
    nlohmann::json status;
    CHECK(wait_ready_tracks(*daemon, endpoint, status, 2));
    CHECK(reply_ok(status, true));

    CHECK(wav_playable(wav_song));
    unsigned flac_frames = 0;
    CHECK(flac_playable(flac_song, flac_frames));
    CHECK(pf::exists(outside_song));

    CHECK(stop_daemon(*daemon, daemon->pid()));
    daemon.reset();
    CHECK(!pf::ipc_connect(endpoint, 100));
    return 0;
}

static int serve_case(const std::string& bin, const std::string& cfg) {
    const std::string daemon_exe = bin + "fidenne-cored.exe";
    CHECK(!bin.empty() && pf::is_absolute_path(daemon_exe));
    auto cfg8 = pf::narrow(pf::win_path(cfg));
    CHECK(cfg8);
    const std::string endpoint = pf::admin_endpoint(*cfg8);
    auto daemon = pf::Process::spawn({daemon_exe, {}});
    CHECK(daemon);
    nlohmann::json ready;
    CHECK(wait_ready(*daemon, endpoint, ready, true));
    nlohmann::json status;
    CHECK(admin_call(endpoint, "{\"cmd\":\"status\"}", status));
    CHECK(reply_ok(status, true));
    CHECK(status.contains("serve_enabled") && status["serve_enabled"].is_boolean() && !status["serve_enabled"].get<bool>());
    bool has_tcp = false;
    CHECK(process_has_tcp_socket(DWORD(daemon->pid()), has_tcp));
    CHECK(!has_tcp);
    CHECK(stop_daemon(*daemon, daemon->pid()));
    daemon.reset();
    CHECK(!pf::ipc_connect(endpoint, 100));
    return 0;
}

static int parent_case(const std::string& bin) {
    const std::string daemon_exe = bin + "fidenne-cored.exe";
    CHECK(!bin.empty() && pf::is_absolute_path(daemon_exe));
    // Missing or malformed launcher data must not silently revert to a
    // standalone daemon, an old share list or a previously enabled server.
    for (const auto& field : {L"FIDENNE_PARENT_PID", L"FIDENNE_CONFIG_DIR", L"FIDENNE_MUSIC_ROOTS", L"FIDENNE_SERVE_ENABLED"}) {
        wchar_t previous[32768]{};
        CHECK(GetEnvironmentVariableW(field, previous, 32768) > 0);
        CHECK(SetEnvironmentVariableW(field, nullptr));
        auto invalid = pf::Process::spawn({daemon_exe, {}});
        CHECK(invalid);
        int result = -1;
        CHECK(invalid->wait(10000, &result));
        CHECK(result == (std::wstring(field) == L"FIDENNE_PARENT_PID" ? 6 : 1));
        CHECK(SetEnvironmentVariableW(field, previous));
    }
    auto gone = pf::Process::spawn({bin + "fidenne-core.exe", {"--help"}});
    CHECK(gone);
    int gone_code = -1;
    CHECK(gone->wait(10000, &gone_code));
    const int64_t dead_pid = gone->pid();
    gone.reset();
    CHECK(dead_pid > 0);
    const std::wstring pid_w = std::to_wstring(dead_pid);
    CHECK(SetEnvironmentVariableW(L"FIDENNE_PARENT_PID", pid_w.c_str()));
    auto daemon = pf::Process::spawn({daemon_exe, {}});
    CHECK(daemon);
    int code = -1;
    CHECK(daemon->wait(15000, &code));
    CHECK(code == 6);
    SetEnvironmentVariableW(L"FIDENNE_PARENT_PID", nullptr);
    return 0;
}

static int app_ready_case(const std::string& bin, const std::string& cfg) {
    const std::string daemon_exe = bin + "fidenne-cored.exe";
    CHECK(!bin.empty() && pf::is_absolute_path(daemon_exe));
    auto cfg8 = pf::narrow(pf::win_path(cfg));
    CHECK(cfg8);
    const std::string endpoint = pf::admin_endpoint(*cfg8);
    auto daemon = pf::Process::spawn({daemon_exe, {}});
    CHECK(daemon);
    std::string line;
    CHECK(read_process_line(*daemon, line, 15000));
    auto ready = nlohmann::json::parse(line, nullptr, false);
    CHECK(ready.is_object());
    CHECK(ready.value("ready", false) == true);
    CHECK(ready.value("endpoint", std::string()) == endpoint);
    CHECK(ready.value("port", 0) == 19420);
    CHECK(ready.value("serving", true) == false);

    nlohmann::json reply;
    CHECK(admin_call(endpoint, "{\"cmd\":\"claim.open\"}", reply));
    CHECK(reply.is_object() && reply.value("ok", true) == false && reply.value("error", std::string()) == "unsupported");
    CHECK(admin_call(endpoint, "{\"cmd\":\"pairing.requests\"}", reply));
    CHECK(reply.is_object() && reply.value("ok", true) == false && reply.value("error", std::string()) == "serve_disabled");
    CHECK(admin_call(endpoint, "{\"cmd\":\"pair.close\"}", reply));
    CHECK(reply.is_object() && reply.value("ok", true) == false && reply.value("error", std::string()) == "serve_disabled");
    CHECK(admin_call(endpoint, "{\"cmd\":\"devices.list\"}", reply));
    CHECK(reply.is_object() && reply.value("ok", false) == true && reply.contains("devices") && reply["devices"].is_array());
    CHECK(admin_call(endpoint, "{\"cmd\":\"pairing.approve\",\"request_id\":5}", reply));
    CHECK(reply.is_object() && reply.value("ok", true) == false && reply.value("error", std::string()) == "bad_request");
    CHECK(admin_call(endpoint, "{\"cmd\":7}", reply));
    CHECK(reply.is_object() && reply.value("ok", true) == false && reply.value("error", std::string()) == "bad_request");

    CHECK(stop_daemon(*daemon, daemon->pid()));
    daemon.reset();
    CHECK(!pf::ipc_connect(endpoint, 100));

    // A busy pipe must not produce a successful ready line.
    auto occupied = pf::IpcServer::listen(endpoint);
    CHECK(occupied);
    auto other = pf::Process::spawn({daemon_exe, {}});
    CHECK(other);
    int code = -1;
    CHECK(other->wait(15000, &code));
    CHECK(code == 4);
    CHECK(!read_process_line(*other, line, 1000));
    return 0;
}

int main(int argc, char** argv) {
    CHECK(argc == 2);
    auto exe = pf::self_exe_path();
    auto bin = exe.substr(0, exe.find_last_of("/\\") + 1);
    auto dir = pf::temp_dir() + "/fid core " + std::to_string(GetCurrentProcessId());
    CHECK(!pf::exists(dir) && pf::mkdirs(dir, 0700));
    struct Cleanup {
        std::wstring path;
        ~Cleanup() { std::error_code ec; std::filesystem::remove_all(path, ec); }
    } cleanup{pf::win_path(dir)};
    auto music = dir + "/music";
    auto album = music + "/" + std::string(120, 'a') + "/" + std::string(120, 'b');
    auto track = album + "/\uC74C\uC545 \U0001F3B5.wav";
    CHECK(pf::mkdirs(album, 0700) && wav(track));
    if (std::string(argv[1]) == "roots") {
        WorkerClient worker(bin + "fidenne-scan-worker.exe");
        CHECK(fileops::access(track.c_str(), R_OK) == 0);
        std::string outcome;
        auto reply = worker.probe(track, outcome);
        CHECK(reply && reply->value("ok", false) && reply->value("sample_rate_hz", 0) == 44100);
        bool read = false;
        json metadata;
        auto fp = worker.fingerprint(track, &read, &metadata);
        CHECK(read && metadata.is_object() && metadata.value("ok", false));
        CHECK(metadata.value("sample_rate_hz", 0) == 44100 && !metadata.contains("art"));
        CHECK(metadata["content_fp"] == (*reply)["content_fp"] && !fp.empty());
        HANDLE child = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, DWORD(worker.pid()));
        CHECK(child);
        DWORD priority = GetPriorityClass(child);
        CloseHandle(child);
        CHECK(priority == IDLE_PRIORITY_CLASS);
    }
    auto cfg = dir + "/config";
    CHECK(SetEnvironmentVariableW(L"FIDENNE_CONFIG_DIR", pf::win_path(cfg).c_str()));
    CHECK(SetEnvironmentVariableW(L"FIDENNE_MUSIC_ROOTS", pf::win_path(music).c_str()));
    CHECK(SetEnvironmentVariableW(L"FIDENNE_SERVE_ENABLED", L"false"));
    CHECK(SetEnvironmentVariableW(L"FIDENNE_MDNS_ENABLED", L"false"));
    CHECK(SetEnvironmentVariableW(L"FIDENNE_HOST_TYPE", L"app"));
    CHECK(SetEnvironmentVariableW(L"FIDENNE_PARENT_PID", std::to_wstring(GetCurrentProcessId()).c_str()));
    const std::string mode = argv[1];
    if (mode == "kill") return kill_case(bin, cfg, music);
    if (mode == "pipe") return pipe_case(bin, cfg);
    if (mode == "paths") return paths_case(bin, dir, cfg);
    if (mode == "serve") return serve_case(bin, cfg);
    if (mode == "parent") return parent_case(bin);
    if (mode == "appready") return app_ready_case(bin, cfg);
    if (std::string(argv[1]) == "two") return two_case(bin, cfg);
    const bool stop_test = std::string(argv[1]) == "stop";
    const bool power_test = std::string(argv[1]) == "power";
    const std::string saver = dir + "/test-saver";
    CHECK(SetEnvironmentVariableW(L"FIDENNE_TEST_BATTERY_SAVER_FLAG", pf::win_path(saver).c_str()));
    if (power_test) CHECK(pf::write_file_atomic(saver, reinterpret_cast<const uint8_t*>("1"), 1, 0600));
    const std::string hang = music + "/stalled.wav", marker = dir + "/waiting";
    if (stop_test) {
        auto write = [](const std::string& path, const std::string& data) {
            return pf::write_file_atomic(path, reinterpret_cast<const uint8_t*>(data.data()), data.size(), 0600);
        };
        CHECK(write(hang, "FIDENNE-HANG-TEST") && write(marker, "FIDENNE-TEST-WAITING"));
        CHECK(SetEnvironmentVariableW(L"FIDENNE_TEST_HANG_READY", pf::win_path(marker).c_str()));
    }
    auto daemon = pf::Process::spawn({bin + "fidenne-cored.exe", {}});
    CHECK(daemon);
    auto cfg8 = pf::narrow(pf::win_path(cfg));
    CHECK(cfg8);
    auto endpoint = pf::admin_endpoint(*cfg8);
    if (power_test) {
        int samples = 0;
        for (int i = 0; i < 150 && samples < 12; ++i) {
            CHECK(!daemon->wait(100));
            auto pipe = pf::ipc_connect(endpoint, 100);
            if (!pipe) continue;
            std::string req = "{\"cmd\":\"status\"}\n", line;
            CHECK(pipe->write_all(req.data(), req.size(), 1000) && pipe->read_line(line, 1 << 20, 5000));
            auto status = json::parse(line, nullptr, false);
            CHECK(status.is_object() && status.value("ok", false) && !status.value("serve_enabled", true));
            CHECK(status["scanner"].is_object() && !status["scanner"].value("scanning", true));
            CHECK(status["scanner"].value("last_scan_ms", int64_t(-1)) == 0);
            ++samples;
        }
        CHECK(samples == 12 && command(bin + "fidenne-core.exe", {"rescan"}));
    }
    if (stop_test) {
        bool hung = false;
        for (int i = 0; i < 150 && !hung; ++i) {
            CHECK(!daemon->wait(100));
            if (pf::exists(marker)) continue;
            auto pipe = pf::ipc_connect(endpoint, 100);
            if (!pipe) continue;
            std::string req = "{\"cmd\":\"status\"}\n", line;
            CHECK(pipe->write_all(req.data(), req.size(), 1000) && pipe->read_line(line, 1 << 20, 5000));
            auto status = json::parse(line, nullptr, false);
            CHECK(status.is_object() && status.value("ok", false) && !status.value("serve_enabled", true));
            hung = status["scanner"].is_object() && status["scanner"].value("scanning", false);
        }
        CHECK(hung && stop_daemon(*daemon) == 0);
        const auto wal = cfg + "/library.db-wal";
        auto info = pf::stat_path(wal);
        CHECK(!pf::exists(wal) || (info && info->size == 0));
        CHECK(pf::remove_file(hang));
        CHECK(SetEnvironmentVariableW(L"FIDENNE_TEST_HANG_READY", nullptr));
        daemon = pf::Process::spawn({bin + "fidenne-cored.exe", {}});
        CHECK(daemon);
    }
    bool indexed = false;
    for (int i = 0; i < 150 && !indexed; ++i) {
        CHECK(!daemon->wait(100));
        auto pipe = pf::ipc_connect(endpoint, 100);
        if (!pipe) continue;
        std::string req = "{\"cmd\":\"status\"}\n", line;
        CHECK(pipe->write_all(req.data(), req.size(), 1000) && pipe->read_line(line, 1 << 20, 5000));
        auto status = nlohmann::json::parse(line, nullptr, false);
        CHECK(status.is_object() && status.value("ok", false) && !status.value("serve_enabled", true));
        indexed = status["roots"].size() == 1 && status["roots"][0].value("tracks", 0) == 1;
    }
    CHECK(indexed);
    if (std::string(argv[1]) == "admin") {
        auto cli = bin + "fidenne-core.exe";
        CHECK(command(cli, {"status", "--quiet"}));
        CHECK(command(cli, {"folders", "list"}));
        CHECK(command(cli, {"settings", "get"}));
        CHECK(command(cli, {"rescan"}));
    }
    CHECK(stop_daemon(*daemon) == 0);
    CHECK(!pf::ipc_connect(endpoint, 100));
    return 0;
}
