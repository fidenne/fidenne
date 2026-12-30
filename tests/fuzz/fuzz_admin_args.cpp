// SPDX-License-Identifier: Apache-2.0
// Fuzzes AdminRpc::handle() for the session admin.* words (and device.forget)
// of tests/contract/words.json. Byte 0 picks the word (data[0] % kWordCount)
// and the caller role ((data[0] / kWordCount) % 3 -> Owner, Admin, Listener);
// the remaining bytes are parsed as the args JSON, so wrong types, arrays,
// nulls, missing required keys, bad formats and role boundaries must never
// crash under JSON_NOEXCEPTION=1.
// One static fixture (temp dir + AuthDb + SettingsStore + fake FolderRoots /
// ServerOps / PairingRequests + AdminRpc) is built on first call, so libFuzzer
// iterations do not create/delete a temp dir each time. Mutations of auth.db /
// settings.json by the RPC are fine for fuzzing; FolderRoots::add is capped so
// the fake root list cannot grow without bound.
#include "core/admin_rpc.hpp"
#include "core/authdb.hpp"
#include "core/settings.hpp"
#include "common/config.hpp"
#include "common/util.hpp"
#include "json.hpp"
#include "platform/fspath.hpp"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace fidenne {

namespace {

struct FakeFolders : FolderRoots {
    std::vector<FolderRoot> roots;
    std::vector<FolderRoot> list() override { return roots; }
    bool roots_locked() override { return false; }
    std::vector<std::string> detection_bases() override { return {}; }
    std::vector<std::string> walked_bases() override { return {}; }
    std::vector<std::string> root_bases() override { return {}; }
    CandidateList candidates(bool) override { return {}; }
    std::string add(const std::string& rp, bool, std::string& id, bool& started) override {
        if (roots.size() >= 4) return "busy";
        FolderRoot r;
        r.root_id = id = "x526b920rcfx3f1175emk63mwa";
        r.path = rp;
        r.state = "online";
        roots.push_back(r);
        started = true;
        return "";
    }
    std::string remove(const std::string& id, int64_t& n) override {
        for (auto it = roots.begin(); it != roots.end(); ++it)
            if (it->root_id == id) { n = it->tracks; roots.erase(it); return ""; }
        return "not_found";
    }
    std::string rescan(const std::string&, bool, bool& started) override { started = true; return ""; }
    bool scanning() override { return false; }
    bool set_rescan_interval_min(int) override { return true; }
};

struct FakeServer : ServerOps {
    bool serving() override { return false; }
    int port() override { return 0; }
    std::vector<BoundAddress> bound_addresses() override { return {}; }
    int active_streams() override { return 0; }
    int active_transcodes() override { return 0; }
    std::set<std::string> online_devices() override { return {}; }
    int device_sockets(const std::string&) override { return 0; }
    int close_device(const std::string&) override { return 0; }
    std::string open_pairing(int, Role, std::string&) override { return "pairing_closed"; }
    bool close_pairing() override { return false; }
    std::string issue_diag_ticket(const Caller&, json&) override { return "busy"; }
};

} // namespace

struct Fx {
    std::string dir;
    AuthDb auth;
    std::unique_ptr<SettingsStore> settings;
    FakeFolders folders;
    FakeServer server;
    NoPairingRequests approvals;
    std::unique_ptr<AdminRpc> rpc;

    Fx() {
        std::error_code ec;
        std::string base = platform::temp_dir();
        if (base.empty()) return;
        dir = base + "/fidenne-fuzz-admin-args";
        std::filesystem::remove_all(dir, ec);
        std::filesystem::create_directories(dir + "/backups", ec);
        if (ec) return;
        if (!auth.open(dir + "/auth.db", dir + "/backups")) return;
        Bytes pub{1, 2, 3};
        // The first device on an unclaimed Core becomes the owner.
        auth.add_device("cj5qbse1cv9eex70zn5s35jhf7", pub, "h", Role::Admin);
        auth.add_device("7q7q7q7q7q7q7q7q7q7q7q7q7q", pub, "h", Role::Admin);
        auth.add_device("8r8r8r8r8r8r8r8r8r8r8r8r8r", pub, "h", Role::Listener);
        std::vector<std::string> warnings;
        Config c = Config::from_env(&warnings);
        c.config_dir = dir;
        settings = std::make_unique<SettingsStore>(dir + "/settings.json", c);
        settings->load();
        AdminEnv e;
        e.auth = &auth;
        e.settings = settings.get();
        e.folders = &folders;
        e.server = &server;
        e.approvals = &approvals;
        e.core_id = "fuzz";
        e.host_type = "headless";
        e.config_dir = dir;
        e.backup_dir = dir + "/backups";
        e.secret = Bytes(32, 7);
        e.started_ms = now_unix_ms();
        rpc = std::make_unique<AdminRpc>(e);
    }
};

Fx& fixture() {
    static Fx fx;
    return fx;
}

// The session admin.* words plus device.forget, in the order of the embedded
// word table in admin_rpc.cpp (which copies tests/contract/words.json verbatim).
constexpr const char* kWords[] = {
    "admin.status", "admin.health", "admin.folders.list", "admin.folders.candidates",
    "admin.folders.browse", "admin.folders.add", "admin.folders.remove", "admin.rescan",
    "admin.devices.list", "admin.devices.rename", "admin.devices.set_role",
    "admin.devices.revoke", "admin.pairing.open", "admin.pairing.close",
    "admin.pairing.requests", "admin.pairing.approve", "admin.pairing.deny",
    "admin.settings.get", "admin.settings.set", "admin.diag.export",
    "admin.backup.status", "device.forget",
};
constexpr size_t kWordCount = sizeof(kWords) / sizeof(kWords[0]);

} // namespace fidenne

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size == 0 || size > 65536) return 0;
    fidenne::Fx& fx = fidenne::fixture();
    if (!fx.rpc) return 0;
    const char* word = fidenne::kWords[data[0] % fidenne::kWordCount];
    fidenne::Caller caller;
    switch ((data[0] / fidenne::kWordCount) % 3) {
        case 0:
            caller.device_id = "cj5qbse1cv9eex70zn5s35jhf7";
            caller.role = fidenne::Role::Owner;
            break;
        case 1:
            caller.device_id = "7q7q7q7q7q7q7q7q7q7q7q7q7q";
            caller.role = fidenne::Role::Admin;
            break;
        default:
            caller.device_id = "8r8r8r8r8r8r8r8r8r8r8r8r8r";
            caller.role = fidenne::Role::Listener;
            break;
    }
    caller.sid = 1;
    caller.session_gen = 1;
    caller.over_tailscale = false;
    std::string s(reinterpret_cast<const char*>(data + 1), size - 1);
    auto j = nlohmann::json::parse(s, nullptr, false);
    if (j.is_discarded()) return 0;
    (void)fx.rpc->handle(caller, word, j);
    return 0;
}
