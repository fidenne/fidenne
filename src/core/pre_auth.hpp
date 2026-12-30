// SPDX-License-Identifier: GPL-3.0-only
// Pre-auth argument shape checks for pair, auth, pair.request and pair.reveal
// (the unauthenticated control-plane words in session.cpp).
#pragma once
#include "admin_rpc.hpp"
#include "common/util.hpp"
#include "json.hpp"

#include <string>

namespace fidenne {

// Pre-auth argument shape check for pair, auth, pair.request, pair.reveal.
// Returns "" when valid, or bad_request.
std::string pre_auth_args_ok(const std::string& cmd, const json& args);

// Typed parse helpers backing pre_auth_args_ok for the two commands whose
// shape includes decoded fields. They preserve the checks session.cpp made
// before handing the decoded values to the approval book.
bool pair_request_args_ok(const json& args, Bytes& spki_out, Bytes& commit_out,
                          std::string& name_out, std::string& platform_out);
bool pair_reveal_args_ok(const json& args, std::string& request_id_out, Bytes& nonce_out, Bytes& sig_out);

} // namespace fidenne
