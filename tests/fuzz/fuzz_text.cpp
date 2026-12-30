// SPDX-License-Identifier: Apache-2.0
// Fuzzes the small text parsers that see client input: control-message JSON
// depth check and parse, base64url, browse cursors, search text to FTS query,
// and Unicode normalization.
#include "common/util.hpp"
#include "core/server.hpp"
#include "json.hpp"
#include "library/library.hpp"
#include <string>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    std::string s(reinterpret_cast<const char*>(data), size);
    if (fidenne::json_depth_ok(s, 16)) {
        auto j = nlohmann::json::parse(s, nullptr, false);
        (void)j;
    }
    fidenne::base64url_decode(s);
    fidenne::decode_cursor(s);
    fidenne::fts_query_from_text(s);
    fidenne::utf8_nfc(s);
    fidenne::utf8_fold_key(s);
    return 0;
}
