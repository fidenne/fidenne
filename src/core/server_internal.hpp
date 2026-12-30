// SPDX-License-Identifier: GPL-3.0-only
// Small helpers shared by listener.cpp, pairing.cpp and session.cpp (not public API).
#pragma once
#include "server.hpp"

#include <initializer_list>
#include <string>
#include <utility>

namespace fidenne::detail {

inline Bytes cat(std::initializer_list<std::pair<const void*, size_t>> parts) {
    Bytes out;
    for (auto& p : parts) out.insert(out.end(), static_cast<const uint8_t*>(p.first), static_cast<const uint8_t*>(p.first) + p.second);
    return out;
}
inline Bytes str_bytes(const std::string& s) { return Bytes(s.begin(), s.end()); }

inline bool send_json(WsConn& ws, const json& j) {
    return ws.send_text(j.dump(-1, ' ', false, json::error_handler_t::replace));
}

inline json refused(const json& id, const std::string& code, const json& data = nullptr) {
    json j = {{"id", id}, {"result", "refused"}, {"code", code}};
    if (data.is_object()) j["data"] = data;
    return j;
}

} // namespace fidenne::detail
