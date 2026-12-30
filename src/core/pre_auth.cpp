// SPDX-License-Identifier: GPL-3.0-only
// Pre-auth argument shape checks (see pre_auth.hpp). JSON_NOEXCEPTION=1:
// every value is checked with is_string() before .get<std::string>(), and
// every key with contains() before indexing.
#include "pre_auth.hpp"
#include "net/tls.hpp"

#include <cstring>

namespace fidenne {
namespace {

bool string_keys_ok(const json& args, const char* const* keys, std::size_t n_keys) {
    if (!args.is_object()) return false;
    for (auto& [k, v] : args.items()) {
        bool known = false;
        for (std::size_t i = 0; i < n_keys; ++i)
            if (k == keys[i]) { known = true; break; }
        if (!known || !v.is_string()) return false;
    }
    return true;
}

} // namespace

bool pair_request_args_ok(const json& args, Bytes& spki_out, Bytes& commit_out, std::string& name_out, std::string& platform_out) {
    if (!args.is_object() || args.size() != 4) return false;
    static const char* kKeys[] = {"device_pub", "commit", "name", "platform"};
    for (const char* k : kKeys)
        if (!args.contains(k) || !args[k].is_string()) return false;
    auto ps = base64url_decode(args["device_pub"].get<std::string>());
    if (!ps || ps->size() != 91) return false;
    static const uint8_t kP256Prefix[27] = {0x30, 0x59, 0x30, 0x13, 0x06, 0x07, 0x2a, 0x86, 0x48, 0xce,
                                            0x3d, 0x02, 0x01, 0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d,
                                            0x03, 0x01, 0x07, 0x03, 0x42, 0x00, 0x04};
    if (std::memcmp(ps->data(), kP256Prefix, sizeof kP256Prefix) != 0) return false;
    EVP_PKEY* k = pkey_from_spki_der(*ps);
    if (!k) return false;
    pkey_free(k);
    auto cs = base64url_decode(args["commit"].get<std::string>());
    if (!cs || cs->size() != 32) return false;
    std::string name = args["name"].get<std::string>();
    if (!AdminRpc::valid_name(name)) return false;
    std::string platform = args["platform"].get<std::string>();
    static const char* kPlatforms[] = {"windows", "macos", "linux", "ios", "ipados", "android"};
    bool known = false;
    for (const char* p : kPlatforms) if (platform == p) { known = true; break; }
    if (!known) return false;
    spki_out = std::move(*ps);
    commit_out = std::move(*cs);
    name_out = std::move(name);
    platform_out = std::move(platform);
    return true;
}

bool pair_reveal_args_ok(const json& args, std::string& request_id_out, Bytes& nonce_out, Bytes& sig_out) {
    if (!args.is_object() || args.size() != 3) return false;
    static const char* kKeys[] = {"request_id", "device_nonce", "sig"};
    for (const char* k : kKeys)
        if (!args.contains(k) || !args[k].is_string()) return false;
    std::string id = args["request_id"].get<std::string>();
    if (id.size() != 26) return false;
    static const char* kIdAlphabet = "0123456789abcdefghjkmnpqrstvwxyz";
    for (char c : id) if (c == '\0' || !std::strchr(kIdAlphabet, c)) return false;
    auto n = base64url_decode(args["device_nonce"].get<std::string>());
    if (!n || n->size() != 32) return false;
    auto s = base64url_decode(args["sig"].get<std::string>());
    if (!s || s->empty() || s->size() > 80) return false;
    request_id_out = std::move(id);
    nonce_out = std::move(*n);
    sig_out = std::move(*s);
    return true;
}

std::string pre_auth_args_ok(const std::string& cmd, const json& args) {
    if (cmd == "pair") {
        static const char* kKeys[] = {"device_pub", "proof", "name", "platform"};
        return string_keys_ok(args, kKeys, sizeof kKeys / sizeof kKeys[0]) ? "" : "bad_request";
    }
    if (cmd == "auth") {
        static const char* kKeys[] = {"device_id", "token", "sig"};
        return string_keys_ok(args, kKeys, sizeof kKeys / sizeof kKeys[0]) ? "" : "bad_request";
    }
    if (cmd == "pair.request") {
        Bytes spki, commit;
        std::string name, platform;
        return pair_request_args_ok(args, spki, commit, name, platform) ? "" : "bad_request";
    }
    if (cmd == "pair.reveal") {
        std::string request_id;
        Bytes nonce, sig;
        return pair_reveal_args_ok(args, request_id, nonce, sig) ? "" : "bad_request";
    }
    return "bad_request";
}

} // namespace fidenne
