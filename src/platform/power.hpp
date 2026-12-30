// SPDX-License-Identifier: Apache-2.0
// Power policy hooks (C-08, PLAN §2b "Power").
//
// While at least one stream is active the system must not idle-sleep; when
// idle the Core never blocks sleep. AwakeGuard is counted across threads: the
// first guard sets the request, the last one clears it.
// Windows: a process-wide power request (PowerCreateRequest +
// PowerSetRequest(PowerRequestSystemRequired)), the cross-thread form of
// SetThreadExecutionState(ES_SYSTEM_REQUIRED), whose state would otherwise end
// with the thread that set it. POSIX: no-op here (macOS IOPMAssertion is C-09).
#pragma once

namespace fidenne::platform {

class AwakeGuard {
public:
    AwakeGuard();
    ~AwakeGuard();
    AwakeGuard(const AwakeGuard&) = delete;
    AwakeGuard& operator=(const AwakeGuard&) = delete;
};

// Number of live guards, and whether the OS request is currently set.
int awake_holders();
bool awake_request_active();

// Windows battery saver on (GetSystemPowerStatus SystemStatusFlag). The Core
// then refuses new transcodes and defers automatic scans. POSIX: false.
bool battery_saver_on();

// App host: lower CPU priority (Windows BELOW_NORMAL_PRIORITY_CLASS; POSIX: no-op).
void lower_priority();

struct PowerPolicy {
    bool saving;
    bool allows_scan(bool manual) const { return manual || !saving; }
    bool allows_stream(bool transcode) const { return !transcode || !saving; }
};
inline PowerPolicy power_policy() { return {battery_saver_on()}; }

} // namespace fidenne::platform
