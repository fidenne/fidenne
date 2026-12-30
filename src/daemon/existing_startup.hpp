// SPDX-License-Identifier: GPL-3.0-only
// Internal startup choice. No switch, environment variable or remote command selects ExistingOnly.
#pragma once
#ifdef _WIN32
#include "core/settings.hpp"
#include "platform/fspath.hpp"
#include <functional>

namespace fidenne::daemon {

enum class StartupMode { Invalid, Ordinary, ExistingOnly };
constexpr int kStartupRejected = 7;

struct PriorApproval {
    int version = 0;
    uint64_t generation = 0;
    int64_t parent_pid = 0;
    std::string profile, core_id, settings_sha256;
    EffectiveSettings effective;
    std::vector<std::string> roots;
    platform::InstanceLock::ProfileFiles files{};
};

struct ExistingLaunch {
    Config config;
    std::vector<std::string> warnings;
    PriorApproval prior;  // supplied by the same local owner, never derived from the files under test
    // Same retained parent, registration, local policy, approval and generation. No service calls.
    std::function<bool(const PriorApproval&)> current;
};

// The observer runs only while the verified read-only files and profile lock are held.
// Its result is not authority to start a service after the lock has been released.
using VerifiedObserver = std::function<int(const Config&, const std::string&)>;
int dispatch_startup(StartupMode mode, const ExistingLaunch* existing,
                     const std::function<int()>& ordinary, const VerifiedObserver& verified);

} // namespace fidenne::daemon
#endif
