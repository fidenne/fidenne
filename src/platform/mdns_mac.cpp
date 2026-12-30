// SPDX-License-Identifier: Apache-2.0
// macOS: register `_fidenne-core._tcp` through dns_sd (mDNSResponder) instead
// of opening 5353 ourselves. One registration per bound interface; the SRV
// target is our own host name "fidenne-<id16>.local" with A/AAAA records we
// register, so the Mac's computer name (often the user's name) never appears.
#if defined(__APPLE__)

#include "common/log.hpp"
#include "common/util.hpp"
#include "net/mdns.hpp"
#include "net/tls.hpp"

#include <arpa/inet.h>
#include <atomic>
#include <cstring>
#include <dns_sd.h>
#include <ifaddrs.h>
#include <map>
#include <mutex>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <thread>

namespace fidenne::mdns {

namespace {

struct Reg {
    IfaceAddrs addrs;
    DNSServiceRef svc = nullptr;
    std::vector<DNSRecordRef> host_records;
};

std::string txt_for(const ServiceInfo& s) { return txt_rdata(s); }

void DNSSD_API on_register(DNSServiceRef, DNSServiceFlags, DNSServiceErrorType err, const char* name, const char*,
                           const char*, void* ctx);
void DNSSD_API on_record(DNSServiceRef, DNSRecordRef, DNSServiceFlags, DNSServiceErrorType err, void*) {
    if (err != kDNSServiceErr_NoError) log::warn("mdns_record_failed", {{"err", int64_t(err)}});
}

} // namespace

struct Advertiser::Impl {
    Options o;
    ServiceInfo svc;
    mutable std::mutex mu;
    std::thread th;
    std::atomic<bool> stopping{false};
    bool running = false;
    DNSServiceRef conn = nullptr;   // shared connection for host records
    std::map<uint32_t, Reg> regs;   // ifindex -> registration

    void loop();
    void refresh();
    void add(uint32_t idx, const IfaceAddrs& a);
    void remove(uint32_t idx);
};

namespace {
void DNSSD_API on_register(DNSServiceRef, DNSServiceFlags, DNSServiceErrorType err, const char* name, const char*,
                           const char*, void* ctx) {
    auto* m = static_cast<Advertiser::Impl*>(ctx);
    if (err != kDNSServiceErr_NoError) { log::warn("mdns_register_failed", {{"err", int64_t(err)}}); return; }
    std::lock_guard<std::mutex> g(m->mu);
    if (name && m->svc.instance != name) {
        m->svc.instance = name;   // mDNSResponder renamed after a conflict
        log::warn("mdns_conflict_renamed");
    }
}
} // namespace

Advertiser::Advertiser(Options opts) : impl_(std::make_unique<Impl>()) { impl_->o = std::move(opts); }
Advertiser::~Advertiser() { stop(); }

std::string Advertiser::instance() const {
    std::lock_guard<std::mutex> g(impl_->mu);
    return impl_->svc.instance;
}

void Advertiser::Impl::add(uint32_t idx, const IfaceAddrs& a) {
    Reg r;
    r.addrs = a;
    std::string host = svc.host_name() + ".";
    for (auto& v4 : a.v4) {
        DNSRecordRef rec = nullptr;
        if (DNSServiceRegisterRecord(conn, &rec, kDNSServiceFlagsUnique, idx, host.c_str(), kDNSServiceType_A,
                                     kDNSServiceClass_IN, 4, v4.data(), kHostTtl, on_record, this) == kDNSServiceErr_NoError)
            r.host_records.push_back(rec);
    }
    for (auto& v6 : a.v6) {
        DNSRecordRef rec = nullptr;
        if (DNSServiceRegisterRecord(conn, &rec, kDNSServiceFlagsUnique, idx, host.c_str(), kDNSServiceType_AAAA,
                                     kDNSServiceClass_IN, 16, v6.data(), kHostTtl, on_record, this) == kDNSServiceErr_NoError)
            r.host_records.push_back(rec);
    }
    std::string txt = txt_for(svc);
    DNSServiceErrorType e = DNSServiceRegister(&r.svc, 0, idx, svc.instance.c_str(), kServiceType, "local.", host.c_str(),
                                               htons(svc.port), uint16_t(txt.size()), txt.data(), on_register, this);
    if (e != kDNSServiceErr_NoError) {
        log::warn("mdns_register_failed", {{"err", int64_t(e)}});
        for (auto rec : r.host_records) DNSServiceRemoveRecord(conn, rec, 0);
        return;
    }
    regs[idx] = std::move(r);
}

void Advertiser::Impl::remove(uint32_t idx) {
    auto it = regs.find(idx);
    if (it == regs.end()) return;
    // Deallocating a registration sends the goodbye packets.
    if (it->second.svc) DNSServiceRefDeallocate(it->second.svc);
    for (auto rec : it->second.host_records) DNSServiceRemoveRecord(conn, rec, 0);
    regs.erase(it);
}

void Advertiser::Impl::refresh() {
    std::vector<std::string> bound = o.bound_ips ? o.bound_ips() : std::vector<std::string>{};
    std::vector<IfEntry> entries;
    ifaddrs* list = nullptr;
    if (!bound.empty() && getifaddrs(&list) == 0) {
        for (ifaddrs* i = list; i; i = i->ifa_next) {
            if (!i->ifa_addr || !i->ifa_name) continue;
            int fam = i->ifa_addr->sa_family;
            if (fam != AF_INET && fam != AF_INET6) continue;
            IfEntry e;
            e.name = i->ifa_name;
            e.index = if_nametoindex(i->ifa_name);
            e.up = i->ifa_flags & IFF_UP;
            e.multicast = i->ifa_flags & IFF_MULTICAST;
            e.ip = sockaddr_ip(i->ifa_addr);
            entries.push_back(std::move(e));
        }
        freeifaddrs(list);
    }
    // LAN-class listener addresses on eligible interfaces only (PLAN §6.1).
    std::map<uint32_t, IfaceAddrs> next;
    for (auto& [idx, l] : select_links(entries, bound)) next[idx] = l.addrs;
    std::string st = (o.claimed && o.claimed()) ? "ready" : "unclaimed";
    bool st_changed = false;
    {
        std::lock_guard<std::mutex> g(mu);
        if (st != svc.st) { svc.st = st; st_changed = true; }
    }
    if (st_changed) {
        log::info("mdns_state", {{"st", st}});
        std::string txt = txt_for(svc);
        for (auto& [idx, r] : regs)
            if (r.svc) DNSServiceUpdateRecord(r.svc, nullptr, 0, uint16_t(txt.size()), txt.data(), kOtherTtl);
    }
    std::vector<uint32_t> gone;
    for (auto& [idx, r] : regs) {
        auto n = next.find(idx);
        if (n == next.end() || n->second.v4 != r.addrs.v4 || n->second.v6 != r.addrs.v6) gone.push_back(idx);
    }
    for (auto idx : gone) remove(idx);
    bool changed = !gone.empty();
    for (auto& [idx, a] : next)
        if (!regs.count(idx)) { add(idx, a); changed = true; }
    if (changed) log::info("mdns_interfaces", {{"count", int64_t(regs.size())}});
}

void Advertiser::Impl::loop() {
    int64_t next_refresh = 0;
    while (!stopping) {
        int64_t now = mono_ms();
        if (now >= next_refresh) {
            refresh();
            next_refresh = now + int64_t(std::max(1, o.refresh_sec)) * 1000;
        }
        // Callbacks for registrations arrive on each ref's socket.
        std::vector<pollfd> pf;
        std::vector<DNSServiceRef> refs;
        pf.push_back({DNSServiceRefSockFD(conn), POLLIN, 0});
        refs.push_back(conn);
        for (auto& [idx, r] : regs)
            if (r.svc) { pf.push_back({DNSServiceRefSockFD(r.svc), POLLIN, 0}); refs.push_back(r.svc); }
        int timeout = int(std::max<int64_t>(0, std::min<int64_t>(next_refresh - mono_ms(), 500)));
        if (::poll(pf.data(), nfds_t(pf.size()), timeout) > 0)
            for (size_t i = 0; i < pf.size(); ++i)
                if (pf[i].revents & POLLIN) DNSServiceProcessResult(refs[i]);
    }
    std::vector<uint32_t> all;
    for (auto& [idx, r] : regs) all.push_back(idx);
    for (auto idx : all) remove(idx);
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
    if (DNSServiceCreateConnection(&m.conn) != kDNSServiceErr_NoError) { log::error("mdns_daemon_unavailable"); return false; }
    m.stopping = false;
    m.running = true;
    m.th = std::thread([&m] { m.loop(); });
    log::info("mdns_started", {{"port", int64_t(m.svc.port)}, {"ht", m.svc.ht}});
    return true;
}

void Advertiser::stop() {
    Impl& m = *impl_;
    if (!m.running) return;
    m.stopping = true;
    if (m.th.joinable()) m.th.join();
    if (m.conn) DNSServiceRefDeallocate(m.conn);
    m.conn = nullptr;
    m.running = false;
}

} // namespace fidenne::mdns

#endif
