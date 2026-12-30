// SPDX-License-Identifier: Apache-2.0
#include "util.hpp"

#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/crypto.h>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <stdexcept>

#include "platform/fspath.hpp"   // file helpers live in the platform layer (C-08)

extern "C" {
#include "utf8proc.h"
}

namespace fidenne {

std::string to_hex(const uint8_t* p, size_t n) {
    static const char* d = "0123456789abcdef";
    std::string s; s.resize(n * 2);
    for (size_t i = 0; i < n; ++i) { s[2*i] = d[p[i] >> 4]; s[2*i+1] = d[p[i] & 15]; }
    return s;
}

std::optional<Bytes> from_hex(std::string_view s) {
    if (s.size() % 2) return std::nullopt;
    Bytes out(s.size() / 2);
    auto v = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        return -1;  // strict: lower case only
    };
    for (size_t i = 0; i < out.size(); ++i) {
        int a = v(s[2*i]), b = v(s[2*i+1]);
        if (a < 0 || b < 0) return std::nullopt;
        out[i] = uint8_t(a << 4 | b);
    }
    return out;
}

std::string base32_crockford(const uint8_t* p, size_t n, bool lower) {
    static const char* up = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
    static const char* lo = "0123456789abcdefghjkmnpqrstvwxyz";
    const char* a = lower ? lo : up;
    std::string out;
    uint32_t buf = 0; int bits = 0;
    for (size_t i = 0; i < n; ++i) {
        buf = (buf << 8) | p[i]; bits += 8;
        while (bits >= 5) { out.push_back(a[(buf >> (bits - 5)) & 31]); bits -= 5; }
    }
    if (bits > 0) out.push_back(a[(buf << (5 - bits)) & 31]);
    return out;
}

static const char* B64URL = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
static const char* B64STD = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static std::string b64(const uint8_t* p, size_t n, const char* a, bool pad) {
    std::string out;
    size_t i = 0;
    for (; i + 2 < n; i += 3) {
        uint32_t v = p[i] << 16 | p[i+1] << 8 | p[i+2];
        out += a[v >> 18 & 63]; out += a[v >> 12 & 63]; out += a[v >> 6 & 63]; out += a[v & 63];
    }
    if (i + 1 == n) {
        uint32_t v = p[i] << 16;
        out += a[v >> 18 & 63]; out += a[v >> 12 & 63];
        if (pad) out += "==";
    } else if (i + 2 == n) {
        uint32_t v = p[i] << 16 | p[i+1] << 8;
        out += a[v >> 18 & 63]; out += a[v >> 12 & 63]; out += a[v >> 6 & 63];
        if (pad) out += "=";
    }
    return out;
}

std::string base64url(const uint8_t* p, size_t n) { return b64(p, n, B64URL, false); }
std::string base64_std(const uint8_t* p, size_t n) { return b64(p, n, B64STD, true); }

std::optional<Bytes> base64url_decode(std::string_view s) {
    if (s.size() % 4 == 1) return std::nullopt;
    Bytes out;
    uint32_t buf = 0; int bits = 0;
    for (char c : s) {
        const char* f = (c == 0) ? nullptr : std::strchr(B64URL, c);
        if (!f) return std::nullopt;
        buf = (buf << 6) | uint32_t(f - B64URL); bits += 6;
        if (bits >= 8) { out.push_back(uint8_t(buf >> (bits - 8))); bits -= 8; }
    }
    // strict: leftover bits must be zero
    if (bits > 0 && (buf & ((1u << bits) - 1))) return std::nullopt;
    return out;
}

Bytes random_bytes(size_t n) {
    Bytes b(n);
    if (n && RAND_bytes(b.data(), int(n)) != 1) throw std::runtime_error("RAND_bytes failed");
    return b;
}

Bytes sha256(const uint8_t* p, size_t n) {
    Bytes out(32);
    unsigned int len = 32;
    EVP_Digest(p, n, out.data(), &len, EVP_sha256(), nullptr);
    return out;
}

Bytes hmac_sha256(const Bytes& key, const uint8_t* p, size_t n) {
    Bytes out(32);
    unsigned int len = 32;
    HMAC(EVP_sha256(), key.data(), int(key.size()), p, n, out.data(), &len);
    return out;
}

bool const_time_eq(const uint8_t* a, const uint8_t* b, size_t n) { return CRYPTO_memcmp(a, b, n) == 0; }

int64_t now_unix_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}
int64_t now_unix_sec() { return now_unix_ms() / 1000; }
int64_t mono_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

bool utf8_valid(std::string_view s) {
    const auto* p = reinterpret_cast<const utf8proc_uint8_t*>(s.data());
    utf8proc_ssize_t n = utf8proc_ssize_t(s.size());
    while (n > 0) {
        utf8proc_int32_t cp;
        utf8proc_ssize_t r = utf8proc_iterate(p, n, &cp);
        if (r <= 0 || cp < 0) return false;
        p += r; n -= r;
    }
    return true;
}

std::optional<std::string> utf8_nfc(std::string_view s) {
    if (!utf8_valid(s)) return std::nullopt;
    if (s.empty()) return std::string();
    std::string tmp(s);
    utf8proc_uint8_t* r = utf8proc_NFC(reinterpret_cast<const utf8proc_uint8_t*>(tmp.c_str()));
    if (!r) return std::nullopt;
    std::string out(reinterpret_cast<char*>(r));
    free(r);
    return out;
}

std::string utf8_fold_key(std::string_view s) {
    std::string tmp(s);
    utf8proc_uint8_t* r = nullptr;
    utf8proc_ssize_t n = utf8proc_map(reinterpret_cast<const utf8proc_uint8_t*>(tmp.data()), utf8proc_ssize_t(tmp.size()), &r,
        utf8proc_option_t(UTF8PROC_STABLE | UTF8PROC_COMPOSE | UTF8PROC_CASEFOLD | UTF8PROC_STRIPCC));
    if (n < 0 || !r) return trim(tmp);
    std::string out(reinterpret_cast<char*>(r), size_t(n));
    free(r);
    return trim(out);
}

size_t utf8_codepoints(std::string_view s) {
    size_t c = 0;
    for (unsigned char ch : s) if ((ch & 0xC0) != 0x80) ++c;
    return c;
}

std::string utf8_sanitize(std::string_view s, size_t max_bytes) {
    std::string out;
    const auto* p = reinterpret_cast<const utf8proc_uint8_t*>(s.data());
    utf8proc_ssize_t n = utf8proc_ssize_t(s.size());
    while (n > 0) {
        utf8proc_int32_t cp;
        utf8proc_ssize_t r = utf8proc_iterate(p, n, &cp);
        if (r <= 0 || cp < 0) { r = 1; cp = 0xFFFD; }
        p += r; n -= r;
        if (cp == 0) break;  // stop at embedded NUL
        if (cp < 0x20 || cp == 0x7F) cp = ' ';
        utf8proc_uint8_t enc[4];
        utf8proc_ssize_t el = utf8proc_encode_char(cp, enc);
        if (out.size() + size_t(el) > max_bytes) break;
        out.append(reinterpret_cast<char*>(enc), size_t(el));
    }
    auto nfc = utf8_nfc(out);
    return trim(nfc ? *nfc : out);
}

std::string trim(std::string_view s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b-1] == ' ' || s[b-1] == '\t' || s[b-1] == '\r' || s[b-1] == '\n')) --b;
    return std::string(s.substr(a, b - a));
}

// The POSIX bodies moved unchanged to src/platform/fspath_posix.cpp; Windows
// uses UTF-16 long paths and user-only ACLs (src/platform/fspath_win.cpp).
std::optional<Bytes> read_file_bounded(const std::string& path, size_t max) { return platform::read_file_bounded(path, max); }
bool write_file_atomic(const std::string& path, const uint8_t* p, size_t n, int mode) {
    return platform::write_file_atomic(path, p, n, mode);
}
bool mkdirs(const std::string& path, int mode) { return platform::mkdirs(path, mode); }

} // namespace fidenne
