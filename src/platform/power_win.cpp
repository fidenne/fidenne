// SPDX-License-Identifier: Apache-2.0
// Windows power hooks: one process-wide PowerRequestSystemRequired, set while
// any AwakeGuard lives.
#if defined(_WIN32)

#include "platform/power.hpp"
#ifdef FIDENNE_TEST_HOOKS
#include "platform/fspath.hpp"
#include <cstdlib>
#endif

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <mutex>

namespace fidenne::platform {

namespace {
std::mutex g_mu;
int g_holders = 0;
HANDLE g_req = nullptr;
bool g_active = false;

HANDLE request() {
    if (!g_req) {
        REASON_CONTEXT rc{};
        rc.Version = POWER_REQUEST_CONTEXT_VERSION;
        rc.Flags = POWER_REQUEST_CONTEXT_SIMPLE_STRING;
        rc.Reason.SimpleReasonString = const_cast<LPWSTR>(L"FIDENNE Core: streaming to a device");
        g_req = PowerCreateRequest(&rc);
        if (g_req == INVALID_HANDLE_VALUE) g_req = nullptr;
    }
    return g_req;
}
} // namespace

AwakeGuard::AwakeGuard() {
    std::lock_guard<std::mutex> g(g_mu);
    if (g_holders++ == 0) {
        HANDLE r = request();
        g_active = r && PowerSetRequest(r, PowerRequestSystemRequired);
    }
}

AwakeGuard::~AwakeGuard() {
    std::lock_guard<std::mutex> g(g_mu);
    if (--g_holders == 0 && g_active) {
        PowerClearRequest(g_req, PowerRequestSystemRequired);
        g_active = false;
    }
}

int awake_holders() { std::lock_guard<std::mutex> g(g_mu); return g_holders; }
bool awake_request_active() { std::lock_guard<std::mutex> g(g_mu); return g_active; }

bool battery_saver_on() {
#ifdef FIDENNE_TEST_HOOKS
    if (auto* flag = std::getenv("FIDENNE_TEST_BATTERY_SAVER_FLAG")) return exists(flag);
#endif
    SYSTEM_POWER_STATUS s{};
    return GetSystemPowerStatus(&s) && s.SystemStatusFlag == 1;
}

void lower_priority() {
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
}

} // namespace fidenne::platform

#endif
