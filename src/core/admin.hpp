// SPDX-License-Identifier: GPL-3.0-only
// Local CLI channel over a private Unix socket or current-user Windows pipe,
// one JSON line in, one JSON line out. Never exposed on the network.
#pragma once
#include "net/wake.hpp"
#include "core.hpp"
#include <atomic>
#include <thread>
#include "platform/ipc.hpp"
#ifdef _WIN32
#include "admin_stop.hpp"
#include "admin_marker.hpp"
#include <functional>
#endif

namespace fidenne {

// Every argument is a string, except the list and the object of the settings words
// (their content is checked by AdminRpc::args_ok). json::value() on another type
// would end the process (JSON_NOEXCEPTION).
bool well_typed(const json& req);
// Unique `ip` strings of a server status `bindings` array (local socket status `addresses`).
json unique_binding_addresses(const json& bindings);

class AdminServer {
public:
    explicit AdminServer(Core& c) : core_(c) {}
    ~AdminServer();
    bool start();
    void stop();
    json status();
    json handle(const json& req);
private:
    void loop();
    Core& core_;
#ifdef _WIN32
    // Dormant. No registration, dispatch or fallback to the general JSON path.
    using AuthorityProbe = std::function<detail::AdminAuthority()>;
    void receive_supervisor(detail::AdminStop&, platform::IpcConn&, const AuthorityProbe&);
    static bool finish_supervisor(detail::AdminStop&, detail::SupervisorCleanup, const AuthorityProbe&,
                                  detail::MarkerPipe);
    std::unique_ptr<platform::IpcServer> pipe_;
#else
    int fd_ = -1;
    WakeChannel wake_;
#endif
    std::atomic<bool> stop_{false};
    std::thread th_;
};

} // namespace fidenne
