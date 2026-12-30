// SPDX-License-Identifier: GPL-3.0-only
// fidenne-core.1 closed command set (FR-API-03/04).
#pragma once
#include "server.hpp"

namespace fidenne {

class ControlHandler {
public:
    ControlHandler(Server& s, Core& c) : srv_(s), core_(c) {}
    void handle(Session& s, WsConn& ws, const json& id, const std::string& cmd, const json& args);
private:
    void reply_ok(WsConn& ws, const json& id, const json& data, const char* result = "ok");
    void reply_refused(WsConn& ws, const json& id, const std::string& code);
    Server& srv_;
    Core& core_;
};

} // namespace fidenne
