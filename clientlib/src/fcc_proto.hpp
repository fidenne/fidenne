// SPDX-License-Identifier: Apache-2.0
// The pairing formulas and client-side argument formats of contract v1.1
// (docs/PROTOCOL.md §2.1, §5.2, §7.3; tests/contract/pairing_vectors.json,
// words.json). Pure functions: the session uses them and the golden-vector
// tests run them against the contract files.
#pragma once
#include "fcc_crypto.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <string>

namespace fcc {

inline void append_bytes(Bytes& b, const void* p, size_t n) {
    const uint8_t* q = static_cast<const uint8_t*>(p);
    b.insert(b.end(), q, q + n);
}
inline void append_str(Bytes& b, const std::string& s) { b.insert(b.end(), s.begin(), s.end()); }
inline Bytes label_bytes(const char* label) { return Bytes(label, label + std::strlen(label)); }

// v1 pair: proof = HMAC(code, "fidenne-pair-c1" || exporter || device_pub_der).
inline std::array<uint8_t, 32> pair_proof(const std::string& code, const uint8_t exporter[32], const uint8_t* spki, size_t spki_len) {
    Bytes m = label_bytes("fidenne-pair-c1");
    append_bytes(m, exporter, 32);
    append_bytes(m, spki, spki_len);
    return hmac_sha256(reinterpret_cast<const uint8_t*>(code.data()), code.size(), m.data(), m.size());
}

// server_proof keyed by the code (v1, "fidenne-pair-s1") or by sas_key (approval, "fidenne-pair-s2"):
// HMAC(key, label || exporter || core_id ASCII || device_id ASCII).
inline std::array<uint8_t, 32> pair_server_proof(const uint8_t* key, size_t key_len, const char* label, const uint8_t exporter[32],
                                                 const std::string& core_id, const std::string& device_id) {
    Bytes m = label_bytes(label);
    append_bytes(m, exporter, 32);
    append_str(m, core_id);
    append_str(m, device_id);
    return hmac_sha256(key, key_len, m.data(), m.size());
}

// commit = SHA-256("fidenne-sas-c1" || device_nonce).
inline std::array<uint8_t, 32> sas_commit(const uint8_t device_nonce[32]) {
    Bytes m = label_bytes("fidenne-sas-c1");
    append_bytes(m, device_nonce, 32);
    return sha256(m.data(), m.size());
}

// sas_key = HMAC(key = exporter, "fidenne-sas-v1" || core_id ASCII || device_pub_der (91) || device_nonce || core_nonce).
inline std::array<uint8_t, 32> sas_key(const uint8_t exporter[32], const std::string& core_id, const uint8_t spki[kSpkiLen],
                                       const uint8_t device_nonce[32], const uint8_t core_nonce[32]) {
    Bytes m = label_bytes("fidenne-sas-v1");
    append_str(m, core_id);
    append_bytes(m, spki, kSpkiLen);
    append_bytes(m, device_nonce, 32);
    append_bytes(m, core_nonce, 32);
    return hmac_sha256(exporter, 32, m.data(), m.size());
}

// sas = big-endian uint64 of sas_key[0..8] mod 1,000,000, six digits with leading zeros. out: 7 bytes.
inline void sas_digits(const uint8_t key[32], char out[7]) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v = v << 8 | key[i];
    v %= 1000000u;
    for (int i = 5; i >= 0; --i) { out[i] = char('0' + v % 10); v /= 10; }
    out[6] = 0;
}

// The message the device signs in pair.reveal: "fidenne-pair-r1" || exporter || core_id ASCII || device_nonce.
inline Bytes request_sig_msg(const uint8_t exporter[32], const std::string& core_id, const uint8_t device_nonce[32]) {
    Bytes m = label_bytes("fidenne-pair-r1");
    append_bytes(m, exporter, 32);
    append_str(m, core_id);
    append_bytes(m, device_nonce, 32);
    return m;
}

// id26: 26 characters of lower-case Crockford base32 (0-9a-hjkmnp-tv-z).
inline bool is_id26(const std::string& s) {
    if (s.size() != 26) return false;
    for (char c : s) {
        const bool digit = c >= '0' && c <= '9';
        const bool letter = c >= 'a' && c <= 'z' && c != 'i' && c != 'l' && c != 'o' && c != 'u';
        if (!digit && !letter) return false;
    }
    return true;
}

// platform enum of pair / pair.request.
inline bool platform_ok(const std::string& p) {
    for (const char* k : {"windows", "macos", "linux", "ios", "ipados", "android"})
        if (p == k) return true;
    return false;
}

// Code points the contract's `name` format forbids: general categories Cc, Cf, Zl and Zp (Unicode 15).
inline bool name_forbidden_cp(uint32_t c) {
    if (c < 0x20 || (c >= 0x7F && c <= 0x9F)) return true;                  // Cc
    if (c == 0x2028 || c == 0x2029) return true;                             // Zl, Zp
    static const uint32_t cf[][2] = {
        {0x00AD, 0x00AD}, {0x0600, 0x0605}, {0x061C, 0x061C}, {0x06DD, 0x06DD}, {0x070F, 0x070F}, {0x0890, 0x0891},
        {0x08E2, 0x08E2}, {0x180E, 0x180E}, {0x200B, 0x200F}, {0x202A, 0x202E}, {0x2060, 0x2064}, {0x2066, 0x206F},
        {0xFEFF, 0xFEFF}, {0xFFF9, 0xFFFB}, {0x110BD, 0x110BD}, {0x110CD, 0x110CD}, {0x13430, 0x1343F},
        {0x1BCA0, 0x1BCA3}, {0x1D173, 0x1D17A}, {0xE0001, 0xE0001}, {0xE0020, 0xE007F}};
    for (const auto& r : cf)
        if (c >= r[0] && c <= r[1]) return true;
    return false;
}

// The client-side part of the `name` format: valid UTF-8 (no overlong forms, no surrogates), 1-64 code points, no
// Cc/Cf/Zl/Zp. NFC is the app's job (Foundation and Dart normalise; this library carries no Unicode tables): a name that
// is not NFC reaches the Core, which refuses it with bad_request.
inline bool name_ok(const std::string& s) {
    size_t i = 0, cps = 0;
    const auto* p = reinterpret_cast<const uint8_t*>(s.data());
    const size_t n = s.size();
    while (i < n) {
        uint32_t c = p[i];
        size_t len = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 0;
        if (!len || i + len > n) return false;
        if (len > 1) c &= 0x3Fu >> (len - 1);
        for (size_t k = 1; k < len; ++k) {
            if ((p[i + k] & 0xC0) != 0x80) return false;
            c = c << 6 | (p[i + k] & 0x3F);
        }
        static const uint32_t kMin[5] = {0, 0, 0x80, 0x800, 0x10000};
        if (c < kMin[len] || c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF)) return false;
        if (name_forbidden_cp(c)) return false;
        i += len;
        if (++cps > 64) return false;
    }
    return cps >= 1;
}

} // namespace fcc
