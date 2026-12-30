// SPDX-License-Identifier: Apache-2.0
// Blocking OpenSSL 3 transport for the shared client library: used by the
// Linux tool and tests now, and by the Windows app later (decision Q3 of the
// integration plan: OpenSSL 3 on Windows). It only moves bytes; everything
// protocol-related stays in fidenne_core_client.
#pragma once
#include "fidenne_core_client.h"

#include <functional>
#include <memory>
#include <string>

typedef struct evp_pkey_st EVP_PKEY;

namespace fcc_openssl {

// The device's P-256 key (kept by the app in its secure store as PEM).
class DeviceKey {
public:
    DeviceKey() = default;
    ~DeviceKey();
    DeviceKey(const DeviceKey&) = delete;
    DeviceKey& operator=(const DeviceKey&) = delete;
    bool generate();
    bool from_pem(const std::string& pem);
    std::string to_pem() const;
    bool point(uint8_t out[65]) const;
    // fcc_sign_fn for fcc_control_auth; ctx is the DeviceKey.
    static int sign(void* ctx, const uint8_t* msg, size_t len, uint8_t* der, size_t* der_len);
private:
    EVP_PKEY* k_ = nullptr;
};

// One TLS 1.3 connection that drives one fcc_session.
class Connection {
public:
    Connection();
    ~Connection();
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    // Connects, handshakes (TLS 1.3 only, no resumption), hands the server key
    // and the exporter to the session. FCC_ERR_PIN comes back as err "core_id_mismatch".
    bool open(const std::string& host, int port, fcc_session* s, int timeout_ms, std::string& err);
    // Writes pending output, then waits up to timeout_ms for input and feeds
    // it. Returns false when the transport closed or failed.
    bool pump(int timeout_ms);
    // Pumps until on_event returns true for an event, the session ends, or the
    // deadline passes. Events are passed to on_event in order.
    bool run_until(const std::function<bool(const fcc_event&)>& on_event, int timeout_ms);
    void close();
    fcc_session* session() const { return s_; }
private:
    struct Impl;
    std::unique_ptr<Impl> p_;
    fcc_session* s_ = nullptr;
};

} // namespace fcc_openssl
