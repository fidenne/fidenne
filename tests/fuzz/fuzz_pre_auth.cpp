// SPDX-License-Identifier: Apache-2.0
// Fuzzes the pre-auth argument shape checks for pair, auth, pair.request and
// pair.reveal. The first byte (modulo 5) picks the command and the remaining
// bytes are parsed as the args JSON, so wrong types, arrays, nulls and deep or
// otherwise weird objects must never crash under JSON_NOEXCEPTION=1.
#include "core/pre_auth.hpp"
#include "json.hpp"

#include <cstdint>
#include <string>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size == 0 || size > 65536) return 0;
    static const char* kCmds[] = {"pair", "auth", "pair.request", "pair.reveal", "other"};
    const char* cmd = kCmds[data[0] % 5];
    std::string s(reinterpret_cast<const char*>(data + 1), size - 1);
    auto j = nlohmann::json::parse(s, nullptr, false);
    if (j.is_discarded()) return 0;
    (void)fidenne::pre_auth_args_ok(cmd, j);
    return 0;
}
