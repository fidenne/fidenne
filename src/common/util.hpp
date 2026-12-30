// SPDX-License-Identifier: Apache-2.0
// Small shared helpers: encoding, hashing, randomness, time, UTF-8.
#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>
#include <optional>

namespace fidenne {

using Bytes = std::vector<uint8_t>;

std::string to_hex(const uint8_t* p, size_t n);
inline std::string to_hex(const Bytes& b) { return to_hex(b.data(), b.size()); }
std::optional<Bytes> from_hex(std::string_view s);

// Crockford base32 (0-9 A-Z without I L O U). Upper case for codes, lower case for ids.
std::string base32_crockford(const uint8_t* p, size_t n, bool lower);
std::string base64url(const uint8_t* p, size_t n);
std::optional<Bytes> base64url_decode(std::string_view s);
std::string base64_std(const uint8_t* p, size_t n);

Bytes random_bytes(size_t n);

Bytes sha256(const uint8_t* p, size_t n);
inline Bytes sha256(std::string_view s) { return sha256(reinterpret_cast<const uint8_t*>(s.data()), s.size()); }
Bytes hmac_sha256(const Bytes& key, const uint8_t* p, size_t n);
inline Bytes hmac_sha256(const Bytes& key, std::string_view s) {
    return hmac_sha256(key, reinterpret_cast<const uint8_t*>(s.data()), s.size());
}
bool const_time_eq(const uint8_t* a, const uint8_t* b, size_t n);

int64_t now_unix_ms();
int64_t now_unix_sec();
int64_t mono_ms();

bool utf8_valid(std::string_view s);
// NFC normalisation. Returns empty optional for invalid UTF-8.
std::optional<std::string> utf8_nfc(std::string_view s);
// Lower-cased NFC used for grouping keys (albums, artists).
std::string utf8_fold_key(std::string_view s);
size_t utf8_codepoints(std::string_view s);
// Replace invalid sequences / control characters so text is safe to store.
std::string utf8_sanitize(std::string_view s, size_t max_bytes);

std::string trim(std::string_view s);

// Read a whole small file (bounded). Returns nullopt on error or if larger than max.
std::optional<Bytes> read_file_bounded(const std::string& path, size_t max);
bool write_file_atomic(const std::string& path, const uint8_t* p, size_t n, int mode);
bool mkdirs(const std::string& path, int mode);

} // namespace fidenne
