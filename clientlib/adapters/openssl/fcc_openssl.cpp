// SPDX-License-Identifier: Apache-2.0
#include "fcc_openssl.hpp"

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <chrono>
#include <cstring>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mutex>
using sock_t = SOCKET;
static const sock_t kBad = INVALID_SOCKET;
static void close_sock(sock_t s) { closesocket(s); }
// Winsock must be started once per process before any socket call. The
// Windows app has no other socket user in this DLL, so the adapter does it.
static bool winsock_up() {
    static std::once_flag once;
    static bool ok = false;
    std::call_once(once, [] { WSADATA w; ok = WSAStartup(MAKEWORD(2, 2), &w) == 0; });
    return ok;
}
#else
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
using sock_t = int;
static const sock_t kBad = -1;
static void close_sock(sock_t s) { ::close(s); }
#endif

namespace fcc_openssl {

DeviceKey::~DeviceKey() { EVP_PKEY_free(k_); }

bool DeviceKey::generate() {
    EVP_PKEY_free(k_);
    k_ = EVP_EC_gen("P-256");
    return k_ != nullptr;
}

bool DeviceKey::from_pem(const std::string& pem) {
    BIO* b = BIO_new_mem_buf(pem.data(), int(pem.size()));
    if (!b) return false;
    EVP_PKEY_free(k_);
    k_ = PEM_read_bio_PrivateKey(b, nullptr, nullptr, nullptr);
    BIO_free(b);
    uint8_t pt[65];
    return k_ && point(pt);
}

std::string DeviceKey::to_pem() const {
    if (!k_) return {};
    BIO* b = BIO_new(BIO_s_mem());
    PEM_write_bio_PrivateKey(b, k_, nullptr, nullptr, 0, nullptr, nullptr);
    char* p = nullptr;
    long n = BIO_get_mem_data(b, &p);
    std::string s(p, size_t(n));
    BIO_free(b);
    return s;
}

bool DeviceKey::point(uint8_t out[65]) const {
    if (!k_) return false;
    size_t n = 0;
    if (EVP_PKEY_get_octet_string_param(k_, "pub", out, 65, &n) != 1) return false;
    return n == 65 && out[0] == 4;
}

int DeviceKey::sign(void* ctx, const uint8_t* msg, size_t len, uint8_t* der, size_t* der_len) {
    auto* self = static_cast<DeviceKey*>(ctx);
    if (!self || !self->k_) return 1;
    EVP_MD_CTX* m = EVP_MD_CTX_new();
    size_t l = *der_len;
    bool ok = EVP_DigestSignInit(m, nullptr, EVP_sha256(), nullptr, self->k_) == 1 && EVP_DigestSign(m, nullptr, &l, msg, len) == 1 &&
              l <= *der_len && EVP_DigestSign(m, der, &l, msg, len) == 1;
    EVP_MD_CTX_free(m);
    *der_len = l;
    return ok ? 0 : 1;
}

struct Connection::Impl {
    SSL_CTX* ctx = nullptr;
    SSL* ssl = nullptr;
    sock_t fd = kBad;
    ~Impl() {
        if (ssl) SSL_free(ssl);
        if (ctx) SSL_CTX_free(ctx);
        if (fd != kBad) close_sock(fd);
    }
};

Connection::Connection() : p_(new Impl) {}
Connection::~Connection() { close(); }

static sock_t tcp_connect(const std::string& host, int port, int timeout_ms, std::string& err) {
#ifdef _WIN32
    if (!winsock_up()) { err = "winsock"; return kBad; }
#endif
    addrinfo hints{}, *res = nullptr;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0 || !res) { err = "resolve"; return kBad; }
    sock_t fd = kBad;
    for (addrinfo* a = res; a; a = a->ai_next) {
        fd = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (fd == kBad) continue;
#ifndef _WIN32
        int fl = fcntl(fd, F_GETFL, 0);
        fcntl(fd, F_SETFL, fl | O_NONBLOCK);
        int r = ::connect(fd, a->ai_addr, a->ai_addrlen);
        if (r != 0) {
            pollfd pf{fd, POLLOUT, 0};
            int soerr = 0;
            socklen_t sl = sizeof soerr;
            if (poll(&pf, 1, timeout_ms) != 1 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) != 0 || soerr != 0) { close_sock(fd); fd = kBad; continue; }
        }
        fcntl(fd, F_SETFL, fl);
#else
        // Non-blocking connect with a deadline, as on POSIX: a blocking
        // connect to an address that does not answer waits ~21 s on Windows.
        u_long nb = 1;
        ioctlsocket(fd, FIONBIO, &nb);
        int r = ::connect(fd, a->ai_addr, int(a->ai_addrlen));
        if (r != 0) {
            if (WSAGetLastError() != WSAEWOULDBLOCK) { close_sock(fd); fd = kBad; continue; }
            fd_set ws, es;
            FD_ZERO(&ws); FD_SET(fd, &ws);
            FD_ZERO(&es); FD_SET(fd, &es);
            timeval tv{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
            int soerr = 0;
            int sl = sizeof soerr;
            if (select(0, nullptr, &ws, &es, &tv) != 1 || !FD_ISSET(fd, &ws) ||
                getsockopt(fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soerr), &sl) != 0 || soerr != 0) { close_sock(fd); fd = kBad; continue; }
        }
        nb = 0;
        ioctlsocket(fd, FIONBIO, &nb);
#endif
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof one);
        break;
    }
    freeaddrinfo(res);
    if (fd == kBad) err = "connect";
    return fd;
}

bool Connection::open(const std::string& host, int port, fcc_session* s, int timeout_ms, std::string& err) {
    s_ = s;
    p_->fd = tcp_connect(host, port, timeout_ms, err);
    if (p_->fd == kBad) return false;
    p_->ctx = SSL_CTX_new(TLS_client_method());
    if (!p_->ctx) { err = "tls_init"; return false; }
    SSL_CTX_set_min_proto_version(p_->ctx, TLS1_3_VERSION);
    SSL_CTX_set_max_proto_version(p_->ctx, TLS1_3_VERSION);
    SSL_CTX_set_session_cache_mode(p_->ctx, SSL_SESS_CACHE_OFF);
    SSL_CTX_set_options(p_->ctx, SSL_OP_NO_TICKET);
    SSL_CTX_set_verify(p_->ctx, SSL_VERIFY_NONE, nullptr);   // trust comes from the core_id pin, not from a CA
    p_->ssl = SSL_new(p_->ctx);
    SSL_set_fd(p_->ssl, int(p_->fd));
#ifndef _WIN32
    timeval tv{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
    setsockopt(p_->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(p_->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
#else
    // Windows takes the timeouts as a DWORD of milliseconds, not a timeval.
    DWORD to = DWORD(timeout_ms > 0 ? timeout_ms : 0);
    setsockopt(p_->fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&to), sizeof to);
    setsockopt(p_->fd, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&to), sizeof to);
#endif
    if (SSL_connect(p_->ssl) != 1) { err = "tls_handshake"; return false; }
    X509* cert = SSL_get1_peer_certificate(p_->ssl);
    if (!cert) { err = "no_certificate"; return false; }
    int n = i2d_X509_PUBKEY(X509_get_X509_PUBKEY(cert), nullptr);
    std::vector<uint8_t> spki(size_t(n > 0 ? n : 0), 0);
    unsigned char* q = spki.data();
    if (n > 0) i2d_X509_PUBKEY(X509_get_X509_PUBKEY(cert), &q);
    X509_free(cert);
    uint8_t ex[32];
    if (SSL_export_keying_material(p_->ssl, ex, 32, FCC_EXPORTER_LABEL, std::strlen(FCC_EXPORTER_LABEL), nullptr, 0, 0) != 1) { err = "no_exporter"; return false; }
    uint32_t r = fcc_session_tls_ready_spki(s, spki.data(), spki.size(), ex);
    if (r == FCC_ERR_PIN) { err = "core_id_mismatch"; return false; }
    if (r != FCC_OK) { err = "tls_ready"; return false; }
    return true;
}

bool Connection::pump(int timeout_ms) {
    if (!p_->ssl) return false;
    std::vector<uint8_t> buf(64 * 1024);
    while (size_t n = fcc_session_take_output(s_, buf.data(), buf.size())) {
        size_t off = 0;
        while (off < n) {
            int w = SSL_write(p_->ssl, buf.data() + off, int(n - off));
            if (w <= 0) return false;
            off += size_t(w);
        }
    }
    if (fcc_session_is_done(s_)) return false;
    if (SSL_pending(p_->ssl) == 0) {
#ifndef _WIN32
        pollfd pf{p_->fd, POLLIN, 0};
        int pr = poll(&pf, 1, timeout_ms);
        if (pr == 0) return true;
        if (pr < 0) return false;
#else
        fd_set rs; FD_ZERO(&rs); FD_SET(p_->fd, &rs);
        timeval tv{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
        int pr = select(0, &rs, nullptr, nullptr, &tv);
        if (pr == 0) return true;
        if (pr < 0) return false;
#endif
    }
    int r = SSL_read(p_->ssl, buf.data(), int(buf.size()));
    if (r <= 0) {
        int e = SSL_get_error(p_->ssl, r);
        return e == SSL_ERROR_WANT_READ;
    }
    fcc_session_feed(s_, buf.data(), size_t(r));
    return true;
}

bool Connection::run_until(const std::function<bool(const fcc_event&)>& on_event, int timeout_ms) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        fcc_event e;
        while (fcc_session_next_event(s_, &e)) if (on_event(e)) return true;
        if (std::chrono::steady_clock::now() >= deadline) return false;
        bool alive = pump(50);
        if (!alive) {
            while (fcc_session_next_event(s_, &e)) if (on_event(e)) return true;
            // flush a final close frame if any
            std::vector<uint8_t> buf(256);
            while (size_t n = fcc_session_take_output(s_, buf.data(), buf.size())) if (p_->ssl) SSL_write(p_->ssl, buf.data(), int(n));
            return false;
        }
    }
}

void Connection::close() {
    if (p_ && p_->ssl) SSL_shutdown(p_->ssl);
    p_.reset(new Impl);
}

} // namespace fcc_openssl
