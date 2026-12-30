// SPDX-License-Identifier: GPL-3.0-only
// Process-wide state of fidenne-cored.
#pragma once
#include "authdb.hpp"
#include "common/config.hpp"
#include "library/artwork.hpp"
#include "library/db.hpp"
#include "library/library.hpp"
#include "library/scanner.hpp"

#include <atomic>
#include <memory>
#include <mutex>

namespace fidenne {

class Server;
class SettingsStore;
class AdminRpc;

struct Health {
    std::atomic<bool> disk_warning{false};
    std::atomic<int64_t> disk_free_mb{-1};
    int64_t started_ms = 0;
    std::string library_db_outcome;
    std::vector<std::string> library_kept_backups;   // LibraryOpenReport::kept_backups
};

// Settings that admin.settings changes while the Core runs (C-03). Written only by the daemon's
// apply step, read anywhere with relaxed loads; Config keeps the start-up values.
struct LiveSettings {
    std::atomic<int> max_streams{4}, max_transcodes{2}, art_cache_mb{512}, rescan_interval_min{360};
    std::atomic<int> bind_mode{int(BindMode::LanAndTailscale)};
    void load(const Config& c) {
        max_streams.store(c.max_streams); max_transcodes.store(c.max_transcodes);
        art_cache_mb.store(c.art_cache_mb); rescan_interval_min.store(c.rescan_interval_min);
        bind_mode.store(int(c.bind_mode));
    }
    int streams() const { return max_streams.load(std::memory_order_relaxed); }
    int transcodes() const { return max_transcodes.load(std::memory_order_relaxed); }
    BindMode bind() const { return BindMode(bind_mode.load(std::memory_order_relaxed)); }
};

struct Core {
    Config cfg;
    LiveSettings live;   // runtime values of the admin settings (read these, not cfg, for them)
    std::string exe_dir;
    AuthDb auth;
    Db lib_db;
    std::mutex lib_mu;
    EVP_PKEY* identity = nullptr;
    std::string core_id;
    Bytes secret;
    std::unique_ptr<Ids> ids;
    std::unique_ptr<WorkerClient> worker;
    std::unique_ptr<ArtCache> art;
    std::unique_ptr<Scanner> scanner;
    std::unique_ptr<Library> library;
    std::unique_ptr<Server> server;
    Health health;
    // PROTOCOL.md §5.1 "claimed": app host is always claimed (owner is the app on
    // this computer); otherwise when an unrevoked owner exists (auth.db v2 roles, C-03).
    // Shared by the status page (C-07), DNS-SD TXT st (C-06) and admin.status.
    bool claimed() { return cfg.host_type == "app" || auth.has_active_owner(); }
    // Persisted settings (C-01) and the admin RPC (C-03); set up by the daemon, null in tools.
    SettingsStore* settings = nullptr;
    AdminRpc* admin_rpc = nullptr;
};

constexpr const char* kVersion = "0.2.0";
// v1.1 features this build implements (PROTOCOL.md §8.4), switched on or not: hello.features and core.info.features.
// The client library reads the hello only and refuses every word of a feature that is not named there.
// admin.1 = roles, §5.3 admin words, device.forget, pair name/platform (C-03).
// claim.1 = claim window and hello.claimed/claim_expires_in_sec (§7.1, C-05).
// pair.approve.1 = pairing by admin approval + SAS (§7.3, C-05).
inline const char* const kFeatures[] = {"admin.1", "events.1", "discovery.1", "status_page.1", "claim.1", "pair.approve.1"};
inline json features_json() { json a = json::array(); for (const char* f : kFeatures) a.push_back(f); return a; }
constexpr const char* kProtocolControl = "fidenne-core.1";
constexpr const char* kProtocolStream = "fidenne-stream.1";

} // namespace fidenne
