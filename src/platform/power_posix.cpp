// SPDX-License-Identifier: Apache-2.0
// POSIX power hooks: counted guard without an OS request (macOS: C-09).
#if !defined(_WIN32)

#include "platform/power.hpp"
#ifdef FIDENNE_TEST_HOOKS
#include "platform/fspath.hpp"
#include <cstdlib>
#endif

#include <mutex>

namespace fidenne::platform {

namespace {
std::mutex g_mu;
int g_holders = 0;
} // namespace

AwakeGuard::AwakeGuard() { std::lock_guard<std::mutex> g(g_mu); ++g_holders; }
AwakeGuard::~AwakeGuard() { std::lock_guard<std::mutex> g(g_mu); --g_holders; }
int awake_holders() { std::lock_guard<std::mutex> g(g_mu); return g_holders; }
bool awake_request_active() { return false; }
bool battery_saver_on() {
#ifdef FIDENNE_TEST_HOOKS
    if (auto* flag = std::getenv("FIDENNE_TEST_BATTERY_SAVER_FLAG")) return exists(flag);
#endif
    return false;
}

void lower_priority() {}

} // namespace fidenne::platform

#endif
