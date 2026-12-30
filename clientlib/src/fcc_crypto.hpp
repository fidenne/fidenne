// SPDX-License-Identifier: Apache-2.0
// Small self-contained primitives so the client library needs no crypto
// library: SHA-1 (WebSocket accept check only), SHA-256, HMAC-SHA-256,
// base64 / base64url, hex, and the P-256 SubjectPublicKeyInfo wrapper.
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fcc {

using Bytes = std::vector<uint8_t>;

std::array<uint8_t, 20> sha1(const uint8_t* p, size_t n);
std::array<uint8_t, 32> sha256(const uint8_t* p, size_t n);
std::array<uint8_t, 32> hmac_sha256(const uint8_t* key, size_t key_len, const uint8_t* p, size_t n);

std::string base64_std(const uint8_t* p, size_t n);
std::string base64url(const uint8_t* p, size_t n);
std::optional<Bytes> base64url_decode(std::string_view s);
std::string to_hex(const uint8_t* p, size_t n);

constexpr size_t kSpkiLen = 91;
// Builds the SPKI DER of an uncompressed P-256 point (04||X||Y).
bool spki_from_p256(const uint8_t point[65], uint8_t out[kSpkiLen]);
// Returns the 65-byte point inside a P-256 SPKI DER, if that is what it is.
bool p256_from_spki(const uint8_t* der, size_t n, uint8_t point[65]);

bool const_time_eq(const uint8_t* a, const uint8_t* b, size_t n);

} // namespace fcc
