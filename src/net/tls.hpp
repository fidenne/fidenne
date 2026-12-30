// SPDX-License-Identifier: Apache-2.0
// TLS 1.3 only (FR-AUTH-01): no 0-RTT, no session tickets, P-256 identity.
#pragma once
#include "net/socket.hpp"
#include "stream.hpp"
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

typedef struct ssl_ctx_st SSL_CTX;
typedef struct ssl_st SSL;
typedef struct evp_pkey_st EVP_PKEY;

namespace fidenne {

using Bytes = std::vector<uint8_t>;

constexpr const char* kExporterLabel = "EXPORTER-fidenne-core-1";

// P-256 key helpers.
EVP_PKEY* p256_generate();
std::string pkey_to_pem(EVP_PKEY* k);          // private key PEM (PKCS#8)
EVP_PKEY* pkey_from_pem(const std::string& pem);
Bytes pkey_spki_der(EVP_PKEY* k);               // SubjectPublicKeyInfo DER
EVP_PKEY* pkey_from_spki_der(const Bytes& der);
std::string spki_fingerprint_hex(const Bytes& spki_der);   // SHA-256 hex (core_id)
Bytes ecdsa_sign_sha256(EVP_PKEY* k, const Bytes& msg);    // DER signature
bool ecdsa_verify_sha256(EVP_PKEY* pub, const Bytes& msg, const Bytes& sig);
void pkey_free(EVP_PKEY* k);

class TlsConn : public ByteStream {
public:
    TlsConn(Socket fd, SSL* ssl, bool server);
    ~TlsConn();
    TlsConn(const TlsConn&) = delete;
    TlsConn& operator=(const TlsConn&) = delete;

    // Blocking I/O with the socket timeouts set by set_timeouts().
    // read returns bytes read, 0 on close, -1 on error/timeout.
    int read(void* p, size_t n) override;
    bool write_all(const void* p, size_t n) override;
    void set_timeouts(int recv_ms, int send_ms);
    // true when data is buffered or the socket becomes readable within ms.
    bool wait_readable(int ms);
    // Thread-safe: makes blocked reads/writes fail (used by revoke).
    void abort();
    bool aborted() const { return aborted_; }
    std::optional<Bytes> exporter() const;          // 32 bytes keyed to this connection
    Bytes peer_spki() const;                        // server cert SPKI (client side)
    std::string peer_ip() const { return peer_ip_; }
    std::string local_ip() const { return local_ip_; }
    Socket fd() const { return fd_; }

private:
    Socket fd_;
    SSL* ssl_;
    bool server_;
    std::atomic<bool> aborted_{false};   // set by abort() from another thread (revoke, stop, lan_only)
    std::mutex wmu_;
    std::string peer_ip_, local_ip_;
};

class TlsServer {
public:
    // Builds a self-signed certificate around the identity key.
    bool init(EVP_PKEY* identity);
    ~TlsServer();
    // Runs the TLS handshake on an accepted socket (takes ownership of fd).
    std::unique_ptr<TlsConn> accept(Socket fd, int handshake_timeout_ms);
private:
    SSL_CTX* ctx_ = nullptr;
};

class TlsClient {
public:
    bool init();
    ~TlsClient();
    // Connects and handshakes; the caller must pin peer_spki() against core_id.
    std::unique_ptr<TlsConn> connect(const std::string& host, int port, int timeout_ms, std::string& err);
private:
    SSL_CTX* ctx_ = nullptr;
};

std::string sockaddr_ip(const void* sa);

} // namespace fidenne
