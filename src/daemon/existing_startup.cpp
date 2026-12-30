// SPDX-License-Identifier: GPL-3.0-only
#ifdef _WIN32
#include "daemon/existing_startup.hpp"
#include "core/authdb.hpp"
#include <algorithm>
#include <openssl/crypto.h>

namespace fidenne::daemon {
namespace {
bool hex_id(const std::string& id) {
    return id.size() == 64 && std::all_of(id.begin(), id.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

struct CheckedIdentity {
    EVP_PKEY* key = nullptr;
    Bytes secret;
    ~CheckedIdentity() {
        if (key) pkey_free(key);
        if (!secret.empty()) OPENSSL_cleanse(secret.data(), secret.size());
    }
};
} // namespace

int dispatch_startup(StartupMode mode, const ExistingLaunch* existing,
                     const std::function<int()>& ordinary, const VerifiedObserver& verified) {
    if (mode == StartupMode::Ordinary && !existing && ordinary) return ordinary();
    if (mode != StartupMode::ExistingOnly || !existing || !existing->current || !verified)
        return kStartupRejected;

    // Snapshot before invoking any callback. A late local change invalidates this same approval.
    const auto prior = existing->prior;
    auto cfg = existing->config;
    const auto current = existing->current;
    if (prior.version != 1 || !prior.generation || !existing->warnings.empty() ||
        cfg.host_type != "app" || cfg.docker || prior.parent_pid <= 0 || prior.parent_pid > 4294967295LL ||
        cfg.parent_pid != prior.parent_pid || cfg.config_dir != prior.profile || cfg.music_roots != prior.roots ||
        !hex_id(prior.core_id) || !hex_id(prior.settings_sha256) || !current(prior)) return kStartupRejected;

    platform::InstanceLock lock;
    if (!lock.take_existing_profile(cfg.config_dir)) return kStartupRejected;
    SettingsStore settings(cfg.settings_json(), cfg);
    if (!settings.load_existing(lock, prior.settings_sha256, prior.effective, prior.roots)) return kStartupRejected;
    const auto files = lock.pin_existing_files();
    if (!files || *files != prior.files) return kStartupRejected;

    // Fresh handles and immutable reads. No migrations, recovery, WAL creation or identity generation.
    Db library;
    AuthDb auth;
    CheckedIdentity identity;
    if (!open_existing_library_db(library, cfg.library_db(), &lock) ||
        !auth.open_existing(cfg.auth_db(), prior.core_id, &identity.key, identity.secret, &lock))
        return kStartupRejected;
    settings.apply(cfg);
    if (!current(prior) || !lock.holds_clean_database(cfg.auth_db()) ||
        !lock.holds_clean_database(cfg.library_db())) return kStartupRejected;
    return verified(cfg, prior.core_id);
}
} // namespace fidenne::daemon
#endif
