// SPDX-License-Identifier: Apache-2.0
// Windows interface listing: GetAdaptersAddresses + the Network List Manager
// category of each adapter's network (fail closed: Unknown never serves).
#if defined(_WIN32)

#include "platform/ifaces.hpp"
#include "platform/fspath.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <netlistmgr.h>
#include <objbase.h>

#include <wrl/client.h>
#include "platform/network_categories.hpp"
#include <cstdlib>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace fidenne::platform {

namespace {

std::string upper_ascii(std::string s) {
    for (auto& c : s) if (c >= 'a' && c <= 'z') c = char(c - 'a' + 'A');
    return s;
}

NetCategory from_nlm(NLM_NETWORK_CATEGORY c) {
    switch (c) {
        case NLM_NETWORK_CATEGORY_PUBLIC: return NetCategory::Public;
        case NLM_NETWORK_CATEGORY_PRIVATE: return NetCategory::Private;
        case NLM_NETWORK_CATEGORY_DOMAIN_AUTHENTICATED: return NetCategory::Domain;
        default: return NetCategory::Unknown;
    }
}

// Keep only the COM apartment and the NLM manager across polls. A network
// profile can change without a visible adapter GUID or IP change.
using Microsoft::WRL::ComPtr;
struct NetworkManager {
    ComPtr<INetworkListManager> nlm;
    bool initialized = false;

    ~NetworkManager() {
        nlm.Reset();
        if (initialized) CoUninitialize();
    }

    detail::NetworkCategories categories(std::string* err) {
        auto failed = [&](const char* reason) {
            if (err) *err = reason;
            nlm.Reset();   // e.g. netprofm restarted: reacquire next time
            return detail::NetworkCategories{};
        };
        if (!initialized) {
            HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            initialized = SUCCEEDED(hr);
            if (!initialized && hr != RPC_E_CHANGED_MODE) return failed("com_init");
        }
        if (!nlm && FAILED(CoCreateInstance(CLSID_NetworkListManager, nullptr, CLSCTX_ALL,
                                            IID_PPV_ARGS(nlm.GetAddressOf()))))
            return failed("nlm_unavailable");
        ComPtr<IEnumNetworkConnections> en;
        if (!nlm || FAILED(nlm->GetNetworkConnections(en.GetAddressOf())) || !en)
            return failed("nlm_connections");

        using Result = detail::NetworkRead;
        auto snapshot = detail::read_categories([&](std::string& id, NetCategory& category) {
            ComPtr<INetworkConnection> connection;
            ULONG fetched = 0;
            HRESULT hr = en->Next(1, connection.GetAddressOf(), &fetched);
            if (hr == S_FALSE && fetched == 0) return Result::End;
            if (hr != S_OK || fetched != 1 || !connection) return Result::Failed;
            GUID guid{};
            wchar_t gs[64];
            if (FAILED(connection->GetAdapterId(&guid)) || !StringFromGUID2(guid, gs, 64))
                return Result::Failed;
            auto key = narrow(gs);
            if (!key) return Result::Failed;
            id = upper_ascii(*key);
            ComPtr<INetwork> network;
            NLM_NETWORK_CATEGORY cat = NLM_NETWORK_CATEGORY_PUBLIC;
            if (FAILED(connection->GetNetwork(network.GetAddressOf())) || !network ||
                FAILED(network->GetCategory(&cat))) return Result::CategoryFailed;
            category = from_nlm(cat);
            return Result::Item;
        });
        if (!snapshot.complete) {
            if (err) *err = "nlm_category";
            nlm.Reset();
        }
        return std::move(snapshot.categories);
    }
};

// Trivial TLS only. A non-trivial TLS destructor runs at DLL_THREAD_DETACH,
// where releasing COM objects or uninitializing COM can deadlock the loader.
thread_local NetworkManager* current_manager = nullptr;

detail::NetworkCategories adapter_categories(std::string* err) {
    if (current_manager) return current_manager->categories(err);
    NetworkManager one_shot;
    return one_shot.categories(err);
}

std::string ip_of(const SOCKADDR* sa) {
    char ip[INET6_ADDRSTRLEN] = {0};
    if (!sa) return {};
    if (sa->sa_family == AF_INET) {
        inet_ntop(AF_INET, &reinterpret_cast<const sockaddr_in*>(sa)->sin_addr, ip, sizeof ip);
    } else if (sa->sa_family == AF_INET6) {
        inet_ntop(AF_INET6, &reinterpret_cast<const sockaddr_in6*>(sa)->sin6_addr, ip, sizeof ip);
    } else {
        return {};
    }
    return ip;
}

} // namespace

struct InterfaceQueryScope::Impl {
    NetworkManager manager;
    NetworkManager* previous = nullptr;
    Impl() : previous(current_manager) { current_manager = &manager; }
    ~Impl() { current_manager = previous; }
};

InterfaceQueryScope::InterfaceQueryScope() : impl_(std::make_unique<Impl>()) {}
InterfaceQueryScope::~InterfaceQueryScope() = default;

std::vector<IfaceAddr> list_iface_addrs(std::string* err) {
    std::vector<IfaceAddr> out;
    ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG len = 16 * 1024;
    std::vector<uint8_t> buf;
    ULONG rc = ERROR_BUFFER_OVERFLOW;
    for (int tries = 0; tries < 4 && rc == ERROR_BUFFER_OVERFLOW; ++tries) {
        buf.resize(len);
        rc = GetAdaptersAddresses(AF_UNSPEC, flags, nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()), &len);
    }
    if (rc != NO_ERROR) { if (err) *err = "get_adapters_addresses"; return out; }

    auto cats = adapter_categories(err);

    for (auto* a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()); a; a = a->Next) {
        std::string guid = upper_ascii(a->AdapterName ? a->AdapterName : "");
        auto friendly = a->FriendlyName ? narrow(a->FriendlyName) : std::optional<std::string>();
        auto cat = cats.find(guid);
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            auto* sa = u->Address.lpSockaddr;
            if (!sa) continue;
            std::string ip = ip_of(sa);
            if (ip.empty()) continue;
            IfaceAddr e;
            e.index = sa->sa_family == AF_INET ? a->IfIndex : (a->IfIndex ? a->IfIndex : a->Ipv6IfIndex);
            e.v6 = sa->sa_family == AF_INET6;
            e.name = friendly ? *friendly : guid;
            e.id = guid;
            e.up = a->OperStatus == IfOperStatusUp;
            e.multicast = !(a->Flags & IP_ADAPTER_NO_MULTICAST);
            e.loopback = a->IfType == IF_TYPE_SOFTWARE_LOOPBACK;
            e.tunnel = a->IfType == IF_TYPE_TUNNEL || a->IfType == IF_TYPE_PPP;
            e.ip = ip;
            e.prefix = u->OnLinkPrefixLength;
            e.category = cat == cats.end() ? NetCategory::Unknown : cat->second;
            out.push_back(std::move(e));
        }
    }
    return out;
}

bool test_ts_iface_hook(const std::string& name) {
#ifdef FIDENNE_TEST_HOOKS
    const char* v = std::getenv("FIDENNE_TEST_TS_IFACE");
    return v && *v && name == v;
#else
    (void)name;
    return false;
#endif
}

} // namespace fidenne::platform

#endif
