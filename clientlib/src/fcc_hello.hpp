// SPDX-License-Identifier: Apache-2.0
// What the Windows pairing screens read before they authenticate (contract v1.1: docs/PROTOCOL.md §2 hello, §7.1
// pairing_locked data, §8.4 compat; tests/contract/compat.json, messages.json, words.json). Pure functions over a parsed
// server message: the session, the blocking runtime and the golden-vector tests use the same code. The library is built
// JSON_NOEXCEPTION, where a type error aborts, so every field is type-checked before it is read.
#pragma once
#include "json.hpp"

#include <cstdint>
#include <string>

namespace fcc {

// pair refused with pairing_locked: data.retry_after_sec, an integer 1-900 (§7.1). 0 when the reply is not that refusal, the
// key is absent (a v1 Core never sends it; the contract says to assume 60 then), or it is outside 1-900.
inline int64_t retry_after_sec(const nlohmann::json& reply) {
    using json = nlohmann::json;
    if (!reply.is_object()) return 0;
    const auto r = reply.find("result"), c = reply.find("code"), d = reply.find("data");
    if (r == reply.end() || !r->is_string() || r->get_ref<const std::string&>() != "refused") return 0;
    if (c == reply.end() || !c->is_string() || c->get_ref<const std::string&>() != "pairing_locked") return 0;
    if (d == reply.end() || !d->is_object()) return 0;
    const auto v = d->find("retry_after_sec");
    if (v == d->end() || !v->is_number_integer()) return 0;
    const json& n = *v;
    if (n.is_number_unsigned()) { const uint64_t u = n.get<uint64_t>(); return u >= 1 && u <= 900 ? int64_t(u) : 0; }
    const int64_t i = n.get<int64_t>();
    return i >= 1 && i <= 900 ? i : 0;
}

// The pre-auth view of a server hello, already accepted by the session (type, protocol, core_id, nonce checked):
//   {"core_id","protocol","pairing_open":bool,"claimed":bool|null,"features":[...]}
// pairing_open that is not a boolean counts as false; claimed absent (a v1 Core) or not a boolean is null = unknown;
// features absent or not an array of short strings is [] = a v1 Core (§8.4), same bounds as the session's own gating.
inline nlohmann::json hello_summary(const nlohmann::json& hello) {
    using json = nlohmann::json;
    json out = {{"core_id", ""}, {"protocol", ""}, {"pairing_open", false}, {"claimed", nullptr}, {"features", json::array()}};
    if (!hello.is_object()) return out;
    const auto ci = hello.find("core_id"), pr = hello.find("protocol"), po = hello.find("pairing_open"), cl = hello.find("claimed"),
               fe = hello.find("features");
    if (ci != hello.end() && ci->is_string()) out["core_id"] = *ci;
    if (pr != hello.end() && pr->is_string()) out["protocol"] = *pr;
    if (po != hello.end() && po->is_boolean()) out["pairing_open"] = *po;
    if (cl != hello.end() && cl->is_boolean()) out["claimed"] = *cl;
    if (fe != hello.end() && fe->is_array() && fe->size() <= 64) {
        json list = json::array();
        for (const auto& f : *fe)
            if (f.is_string() && f.get_ref<const std::string&>().size() <= 64) list.push_back(f);
        out["features"] = list;
    }
    return out;
}

} // namespace fcc
