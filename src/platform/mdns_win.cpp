// SPDX-License-Identifier: Apache-2.0
// Windows: register `_fidenne-core._tcp` through DnsServiceRegister (Windows 10
// 1809+, dnsapi) instead of opening 5353 ourselves, so the system responder
// keeps the port. One registration per bound interface; the host name is
// "fidenne-<id16>.local" (never the computer name). TXT changes re-register.
#if defined(_WIN32)

#include "common/log.hpp"
#include "common/util.hpp"
#include "net/mdns.hpp"
#include "platform/ifaces.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <windns.h>

#include <atomic>
#include <condition_variable>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>

namespace fidenne::mdns {

namespace {

std::wstring widen(const std::string& s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
    return w;
}

struct Reg {
    IfaceAddrs addrs;
    DNS_SERVICE_REGISTER_REQUEST req{};
    PDNS_SERVICE_INSTANCE inst = nullptr;
    HANDLE done = nullptr;   // signalled by the completion callback
    DWORD status = 0;
    DNS_SERVICE_CANCEL cancel{};
};

VOID WINAPI on_complete(DWORD status, PVOID ctx, PDNS_SERVICE_INSTANCE inst) {
    auto* r = static_cast<Reg*>(ctx);
    r->status = status;
    if (inst) DnsServiceFreeInstance(inst);
    // ERROR_CANCELLED is the normal answer to DnsServiceRegisterCancel (measured
    // in C-08: the callback always runs on cancel), not a failure.
    if (status != ERROR_SUCCESS && status != ERROR_CANCELLED) log::warn("mdns_register_failed", {{"err", int64_t(status)}});
    SetEvent(r->done);
}

// DnsServiceConstructInstance takes the instance name without any escaping:
// every '.' starts a new label and a '\' goes on the wire as is (measured in
// C-08: "a\.b" and "a\046b" both arrive split / with the backslash). So the
// label is passed raw, with '.' shown as U+2024 ONE DOT LEADER. If that makes
// it longer than one DNS label, the default name is used: a name is never cut
// (PROTOCOL.md §8.1).
std::string windows_label(const std::string& instance) {
    std::string o;
    for (char c : instance) {
        if (c == '.') o += "\xE2\x80\xA4";
        else o += c;
    }
    return o.size() <= 63 ? o : std::string(kDefaultInstance);
}

} // namespace

struct Advertiser::Impl {
    Options o;
    ServiceInfo svc;
    mutable std::mutex mu;
    std::thread th;
    std::mutex wait_mu;
    std::condition_variable cv;
    bool stopping = false;
    bool running = false;
    std::map<unsigned long, std::unique_ptr<Reg>> regs;   // ifindex -> registration

    void loop();
    void refresh(bool force);
    void add(unsigned long idx, const IfaceAddrs& a);
    void remove(unsigned long idx);
};

Advertiser::Advertiser(Options opts) : impl_(std::make_unique<Impl>()) { impl_->o = std::move(opts); }
Advertiser::~Advertiser() { stop(); }

std::string Advertiser::instance() const {
    std::lock_guard<std::mutex> g(impl_->mu);
    return impl_->svc.instance;
}

void Advertiser::Impl::add(unsigned long idx, const IfaceAddrs& a) {
    auto r = std::make_unique<Reg>();
    r->addrs = a;
    r->done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ServiceInfo s;
    {
        std::lock_guard<std::mutex> g(mu);
        s = svc;
    }
    // Not s.instance_name(): its RFC 6763 §4.3 escapes are not understood here (see windows_label).
    std::wstring name = widen(windows_label(s.instance) + "." + s.service_name());
    std::wstring host = widen(s.host_name());
    std::wstring keys[4] = {L"v", L"id", L"st", L"ht"};
    std::wstring vals[4] = {L"1", widen(s.id16), widen(s.st), widen(s.ht)};
    PCWSTR kp[4], vp[4];
    for (int i = 0; i < 4; ++i) { kp[i] = keys[i].c_str(); vp[i] = vals[i].c_str(); }
    IP4_ADDRESS ip4 = 0;
    IP6_ADDRESS ip6{};
    if (!a.v4.empty()) std::memcpy(&ip4, a.v4[0].data(), 4);
    if (!a.v6.empty()) std::memcpy(ip6.IP6Byte, a.v6[0].data(), 16);
    r->inst = DnsServiceConstructInstance(name.c_str(), host.c_str(), a.v4.empty() ? nullptr : &ip4,
                                          a.v6.empty() ? nullptr : &ip6, s.port, 0, 0, 4, kp, vp);
    if (!r->inst) { CloseHandle(r->done); log::warn("mdns_register_failed", {{"err", int64_t(GetLastError())}}); return; }
    r->req.Version = DNS_QUERY_REQUEST_VERSION1;
    r->req.InterfaceIndex = idx;
    r->req.pServiceInstance = r->inst;
    r->req.pRegisterCompletionCallback = on_complete;
    r->req.pQueryContext = r.get();
    r->req.hCredentials = nullptr;
    r->req.unicastEnabled = FALSE;
    DWORD rc = DnsServiceRegister(&r->req, &r->cancel);
    if (rc != DNS_REQUEST_PENDING) {
        log::warn("mdns_register_failed", {{"err", int64_t(rc)}});
        DnsServiceFreeInstance(r->inst);
        CloseHandle(r->done);
        return;
    }
    regs[idx] = std::move(r);
}

void Advertiser::Impl::remove(unsigned long idx) {
    auto it = regs.find(idx);
    if (it == regs.end()) return;
    Reg& r = *it->second;
    // The Reg is the callback context: free it only after every callback has
    // run. A callback that does not arrive in time leaks the Reg (and its
    // event) instead of risking a use-after-free. Measured on Windows 11 (C-08,
    // 10/10 each): DnsServiceRegisterCancel always runs the callback with
    // ERROR_CANCELLED, and DnsServiceDeRegister returns DNS_REQUEST_PENDING and
    // runs it once more, so neither path leaks in practice.
    bool settled = WaitForSingleObject(r.done, 2000) == WAIT_OBJECT_0;   // registration completion
    if (!settled) {
        DnsServiceRegisterCancel(&r.cancel);
        settled = WaitForSingleObject(r.done, 2000) == WAIT_OBJECT_0;
    } else if (DnsServiceDeRegister(&r.req, nullptr) == DNS_REQUEST_PENDING) {
        settled = WaitForSingleObject(r.done, 2000) == WAIT_OBJECT_0;    // goodbye sent
    }
    if (!settled) {
        log::warn("mdns_callback_late");
        it->second.release();
        regs.erase(it);
        return;
    }
    DnsServiceFreeInstance(r.inst);
    CloseHandle(r.done);
    regs.erase(it);
}

void Advertiser::Impl::refresh(bool force) {
    std::vector<std::string> bound = o.bound_ips ? o.bound_ips() : std::vector<std::string>{};
    std::vector<IfEntry> entries;
    if (!force && !bound.empty()) {
        // Only adapters on a Private or Domain network (C-08, PLAN §2b). This
        // also drops the WSL / Hyper-V vEthernet switches, which have no
        // categorised network: on Windows the interface-name exclusion of
        // select_links cannot see them (C-06 review R2).
        for (const auto& a : platform::serving_iface_addrs()) {
            IfEntry e;
            e.name = a.name;
            e.index = a.index;
            e.up = a.up;
            e.multicast = a.multicast;
            e.prefix = a.prefix;
            e.ip = a.ip;
            entries.push_back(std::move(e));
        }
    }
    // LAN-class listener addresses only (PLAN §6.1).
    std::map<unsigned long, IfaceAddrs> next;
    for (auto& [idx, l] : select_links(entries, bound)) next[idx] = l.addrs;
    std::string st = (o.claimed && o.claimed()) ? "ready" : "unclaimed";
    bool st_changed = false;
    {
        std::lock_guard<std::mutex> g(mu);
        if (st != svc.st) { svc.st = st; st_changed = true; }
    }
    if (st_changed) log::info("mdns_state", {{"st", st}});
    std::vector<unsigned long> gone;
    for (auto& [idx, r] : regs) {
        auto n = next.find(idx);
        if (force || st_changed || n == next.end() || n->second.v4 != r->addrs.v4 || n->second.v6 != r->addrs.v6)
            gone.push_back(idx);
    }
    for (auto idx : gone) remove(idx);
    bool changed = !gone.empty();
    if (!force)
        for (auto& [idx, a] : next)
            if (!regs.count(idx)) { add(idx, a); changed = true; }
    if (changed) log::info("mdns_interfaces", {{"count", int64_t(regs.size())}});
}

void Advertiser::Impl::loop() {
    platform::InterfaceQueryScope iface_queries;
    std::unique_lock<std::mutex> lk(wait_mu);
    while (!stopping) {
        lk.unlock();
        refresh(false);
        lk.lock();
        cv.wait_for(lk, std::chrono::seconds(std::max(1, o.refresh_sec)), [this] { return stopping; });
    }
    lk.unlock();
    refresh(true);   // withdraw everywhere
    log::info("mdns_withdrawn");
}

bool Advertiser::start() {
    Impl& m = *impl_;
    if (m.running) return true;
    if (!m.o.enabled) { log::info("mdns_disabled"); return false; }
    m.svc.port = m.o.port;
    m.svc.ht = m.o.host_type == "app" ? "app" : "headless";
    m.svc.instance = valid_instance(m.o.instance) ? m.o.instance : kDefaultInstance;
    if (!set_identity(m.svc, m.o.core_id)) { log::error("mdns_identity_invalid"); return false; }
    m.stopping = false;
    m.running = true;
    m.th = std::thread([&m] { m.loop(); });
    log::info("mdns_started", {{"port", int64_t(m.svc.port)}, {"ht", m.svc.ht}});
    return true;
}

void Advertiser::stop() {
    Impl& m = *impl_;
    if (!m.running) return;
    {
        std::lock_guard<std::mutex> g(m.wait_mu);
        m.stopping = true;
    }
    m.cv.notify_all();
    if (m.th.joinable()) m.th.join();
    m.running = false;
}

} // namespace fidenne::mdns

#endif
