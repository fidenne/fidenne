// SPDX-License-Identifier: Apache-2.0
// Fuzzes the mDNS parser and the answer logic with untrusted packets from the
// LAN (C-06). Every reply we build must parse back.
#include "net/mdns.hpp"

#include <cstdlib>

using namespace fidenne::mdns;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    static ServiceInfo svc = [] {
        ServiceInfo s;
        s.instance = "FIDENNE Core v1.2";
        set_identity(s, "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");
        return s;
    }();
    static IfaceAddrs ifa = [] {
        IfaceAddrs a;
        a.v4.push_back({192, 168, 1, 20});
        a.v6.push_back({0xfd, 0x12, 0x34, 0x56, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1});
        return a;
    }();
    Message m;
    if (!parse(data, size, m)) return 0;
    for (bool legacy : {false, true}) {
        Reply r = answer(svc, ifa, m, legacy);
        if (r.mode != ReplyMode::None) {
            Message back;
            if (!parse(r.packet.data(), r.packet.size(), back) || !back.response()) std::abort();
        }
    }
    (void)conflicts(svc, m);
    (void)loses_tiebreak(svc, m);
    return 0;
}
