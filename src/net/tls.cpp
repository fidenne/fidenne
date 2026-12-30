// SPDX-License-Identifier: Apache-2.0
#include "tls.hpp"
#include "../common/util.hpp"

#ifndef _WIN32
#include <arpa/inet.h>
#endif
#include <cerrno>
#include <cstring>
#ifndef _WIN32
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#endif
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#ifndef _WIN32
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

namespace fidenne {

EVP_PKEY* p256_generate() { return EVP_EC_gen("P-256"); }

std::string pkey_to_pem(EVP_PKEY* k) {
    BIO* b = BIO_new(BIO_s_mem());
    std::string out;
    if (PEM_write_bio_PrivateKey(b, k, nullptr, nullptr, 0, nullptr, nullptr)) {
        char* p; long n = BIO_get_mem_data(b, &p);
        out.assign(p, size_t(n));
    }
    BIO_free(b);
    return out;
}
EVP_PKEY* pkey_from_pem(const std::string& pem) {
    BIO* b = BIO_new_mem_buf(pem.data(), int(pem.size()));
    EVP_PKEY* k = PEM_read_bio_PrivateKey(b, nullptr, nullptr, nullptr);
    BIO_free(b);
    return k;
}
Bytes pkey_spki_der(EVP_PKEY* k) {
    int n = i2d_PUBKEY(k, nullptr);
    if (n <= 0) return {};
    Bytes out(static_cast<size_t>(n));
    unsigned char* p = out.data();
    i2d_PUBKEY(k, &p);
    return out;
}
EVP_PKEY* pkey_from_spki_der(const Bytes& der) {
    const unsigned char* p = der.data();
    EVP_PKEY* k = d2i_PUBKEY(nullptr, &p, long(der.size()));
    if (k && (p != der.data() + der.size() || EVP_PKEY_get_base_id(k) != EVP_PKEY_EC)) { EVP_PKEY_free(k); return nullptr; }
    if (k) {
        char name[32] = {0}; size_t nl = 0;
        if (!EVP_PKEY_get_group_name(k, name, sizeof name, &nl) || std::strcmp(name, "prime256v1") != 0) { EVP_PKEY_free(k); return nullptr; }
    }
    return k;
}
std::string spki_fingerprint_hex(const Bytes& d) { return to_hex(sha256(d.data(), d.size())); }

Bytes ecdsa_sign_sha256(EVP_PKEY* k, const Bytes& msg) {
    EVP_MD_CTX* c = EVP_MD_CTX_new();
    Bytes sig;
    size_t n = 0;
    if (EVP_DigestSignInit(c, nullptr, EVP_sha256(), nullptr, k) == 1 &&
        EVP_DigestSign(c, nullptr, &n, msg.data(), msg.size()) == 1) {
        sig.resize(n);
        if (EVP_DigestSign(c, sig.data(), &n, msg.data(), msg.size()) == 1) sig.resize(n); else sig.clear();
    }
    EVP_MD_CTX_free(c);
    return sig;
}
bool ecdsa_verify_sha256(EVP_PKEY* pub, const Bytes& msg, const Bytes& sig) {
    if (sig.empty() || sig.size() > 80) return false;
    EVP_MD_CTX* c = EVP_MD_CTX_new();
    bool ok = EVP_DigestVerifyInit(c, nullptr, EVP_sha256(), nullptr, pub) == 1 &&
              EVP_DigestVerify(c, sig.data(), sig.size(), msg.data(), msg.size()) == 1;
    EVP_MD_CTX_free(c);
    return ok;
}
void pkey_free(EVP_PKEY* k) { EVP_PKEY_free(k); }

std::string sockaddr_ip(const void* sav) {
    const sockaddr* sa = static_cast<const sockaddr*>(sav);
    char buf[INET6_ADDRSTRLEN] = {0};
    if (sa->sa_family == AF_INET) inet_ntop(AF_INET, &reinterpret_cast<const sockaddr_in*>(sa)->sin_addr, buf, sizeof buf);
    else if (sa->sa_family == AF_INET6) {
        auto* s6 = reinterpret_cast<const sockaddr_in6*>(sa);
        if (IN6_IS_ADDR_V4MAPPED(&s6->sin6_addr)) inet_ntop(AF_INET, &s6->sin6_addr.s6_addr[12], buf, sizeof buf);
        else inet_ntop(AF_INET6, &s6->sin6_addr, buf, sizeof buf);
    }
    return buf;
}

// ---------------- TlsConn ----------------
TlsConn::TlsConn(Socket fd, SSL* ssl, bool server) : fd_(fd), ssl_(ssl), server_(server) {
    sockaddr_storage ss{}; socklen_t l = sizeof ss;
    if (getpeername(fd, reinterpret_cast<sockaddr*>(&ss), &l) == 0) peer_ip_ = sockaddr_ip(&ss);
    l = sizeof ss;
    if (getsockname(fd, reinterpret_cast<sockaddr*>(&ss), &l) == 0) local_ip_ = sockaddr_ip(&ss);
}
TlsConn::~TlsConn() {
    if (ssl_) { if (!aborted_) SSL_shutdown(ssl_); SSL_free(ssl_); }
    if (fd_ != bad_socket) close_socket(fd_);
}
void TlsConn::set_timeouts(int recv_ms, int send_ms) {
#ifdef _WIN32
    setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&recv_ms), sizeof recv_ms);
    setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&send_ms), sizeof send_ms);
#else
    timeval r{recv_ms / 1000, (recv_ms % 1000) * 1000}, s{send_ms / 1000, (send_ms % 1000) * 1000};
    setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &r, sizeof r);
    setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &s, sizeof s);
#endif
}
int TlsConn::read(void* p, size_t n) {
    if (aborted_) return -1;
    int r = SSL_read(ssl_, p, int(n));
    if (r > 0) return r;
#ifdef _WIN32
    int socket_error = WSAGetLastError();
#endif
    int e = SSL_get_error(ssl_, r);
#ifdef _WIN32
    if (e == SSL_ERROR_WANT_READ || (e == SSL_ERROR_SYSCALL &&
        (socket_error == WSAETIMEDOUT || socket_error == WSAEWOULDBLOCK))) errno = EAGAIN;
#endif
    if (e == SSL_ERROR_ZERO_RETURN) return 0;
    return -1;
}
bool TlsConn::write_all(const void* p, size_t n) {
    std::lock_guard<std::mutex> g(wmu_);
    size_t put = 0;
    while (put < n) {
        if (aborted_) return false;
        int r = SSL_write(ssl_, static_cast<const char*>(p) + put, int(std::min<size_t>(n - put, 1 << 20)));
        if (r <= 0) return false;
        put += size_t(r);
    }
    return true;
}
bool TlsConn::wait_readable(int ms) {
    if (aborted_) return false;
    if (SSL_pending(ssl_) > 0) return true;
    pollfd p{fd_, POLLIN, 0};
    int r = ::poll(&p, 1, ms);
    return r > 0;
}
void TlsConn::abort() { aborted_ = true; ::shutdown(fd_, SHUT_RDWR); }
std::optional<Bytes> TlsConn::exporter() const {
    Bytes out(32);
    if (SSL_export_keying_material(ssl_, out.data(), out.size(), kExporterLabel, std::strlen(kExporterLabel), nullptr, 0, 0) != 1) return std::nullopt;
    return out;
}
Bytes TlsConn::peer_spki() const {
    X509* c = SSL_get1_peer_certificate(ssl_);
    if (!c) return {};
    EVP_PKEY* k = X509_get0_pubkey(c);
    Bytes out = k ? pkey_spki_der(k) : Bytes{};
    X509_free(c);
    return out;
}

namespace {
void harden(SSL_CTX* ctx) {
    SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION);
    SSL_CTX_set_max_proto_version(ctx, TLS1_3_VERSION);
    SSL_CTX_set_options(ctx, SSL_OP_NO_TICKET | SSL_OP_NO_RENEGOTIATION | SSL_OP_NO_COMPRESSION);
    SSL_CTX_set_num_tickets(ctx, 0);
    SSL_CTX_set_max_early_data(ctx, 0);
    SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_OFF);
    SSL_CTX_set1_groups_list(ctx, "X25519:P-256");
    SSL_CTX_set_ciphersuites(ctx, "TLS_AES_128_GCM_SHA256:TLS_AES_256_GCM_SHA384:TLS_CHACHA20_POLY1305_SHA256");
}
bool wait_fd(Socket fd, short ev, int64_t deadline) {
    for (;;) {
        int64_t left = deadline - mono_ms();
        if (left <= 0) return false;
        pollfd p{fd, ev, 0};
        int r = ::poll(&p, 1, int(left));
        if (r > 0) return true;
        if (r < 0 && errno != EINTR) return false;
    }
}
bool handshake(SSL* ssl, Socket fd, bool server, int timeout_ms) {
#ifdef _WIN32
    if (!nonblocking(fd, 1)) return false;
#else
    int fl = fcntl(fd, F_GETFL);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
#endif
    int64_t deadline = mono_ms() + timeout_ms;
    bool ok = false;
    for (;;) {
        int r = server ? SSL_accept(ssl) : SSL_connect(ssl);
        if (r == 1) { ok = true; break; }
        int e = SSL_get_error(ssl, r);
        if (e == SSL_ERROR_WANT_READ) { if (!wait_fd(fd, POLLIN, deadline)) break; }
        else if (e == SSL_ERROR_WANT_WRITE) { if (!wait_fd(fd, POLLOUT, deadline)) break; }
        else break;
    }
#ifdef _WIN32
    if (!nonblocking(fd, 0)) return false;
#else
    fcntl(fd, F_SETFL, fl);
#endif
    ERR_clear_error();
    return ok;
}
} // namespace

// ---------------- TlsServer ----------------
bool TlsServer::init(EVP_PKEY* key) {
    ctx_ = SSL_CTX_new(TLS_server_method());
    if (!ctx_) return false;
    harden(ctx_);
    X509* cert = X509_new();
    ASN1_INTEGER_set(X509_get_serialNumber(cert), 1);
    X509_gmtime_adj(X509_getm_notBefore(cert), -86400);
    X509_gmtime_adj(X509_getm_notAfter(cert), 60L * 60 * 24 * 3650);
    X509_set_pubkey(cert, key);
    X509_NAME* name = X509_get_subject_name(cert);
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>("fidenne-core"), -1, -1, 0);
    X509_set_issuer_name(cert, name);
    bool ok = X509_sign(cert, key, EVP_sha256()) > 0 && SSL_CTX_use_certificate(ctx_, cert) == 1 &&
              SSL_CTX_use_PrivateKey(ctx_, key) == 1 && SSL_CTX_check_private_key(ctx_) == 1;
    X509_free(cert);
    return ok;
}
TlsServer::~TlsServer() { if (ctx_) SSL_CTX_free(ctx_); }

std::unique_ptr<TlsConn> TlsServer::accept(Socket fd, int timeout_ms) {
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof one);
    SSL* ssl = SSL_new(ctx_);
#ifdef _WIN32
    // OpenSSL exposes an int even on Win64. Reject unrepresentable sockets.
    if (!ssl || fd > INT_MAX || !SSL_set_fd(ssl, int(fd))) {
        SSL_free(ssl);
        close_socket(fd);
        return nullptr;
    }
#else
    SSL_set_fd(ssl, fd);
#endif
    if (!handshake(ssl, fd, true, timeout_ms)) { SSL_free(ssl); close_socket(fd); return nullptr; }
    return std::make_unique<TlsConn>(fd, ssl, true);
}

// ---------------- TlsClient ----------------
bool TlsClient::init() {
    ctx_ = SSL_CTX_new(TLS_client_method());
    if (!ctx_) return false;
    harden(ctx_);
    // Trust comes from SPKI pinning against core_id after the handshake.
    SSL_CTX_set_verify(ctx_, SSL_VERIFY_NONE, nullptr);
    return true;
}
TlsClient::~TlsClient() { if (ctx_) SSL_CTX_free(ctx_); }

std::unique_ptr<TlsConn> TlsClient::connect(const std::string& host, int port, int timeout_ms, std::string& err) {
    addrinfo hints{}, *res = nullptr;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICSERV;
    if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0 || !res) { err = "resolve_failed"; return nullptr; }
    Socket fd = bad_socket;
    for (addrinfo* a = res; a; a = a->ai_next) {
#ifdef _WIN32
        fd = ::socket(a->ai_family, a->ai_socktype, 0);
        if (fd == bad_socket) continue;
        if (!nonblocking(fd, 1)) { close_socket(fd); fd = bad_socket; continue; }
#else
        fd = ::socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC, 0);
        if (fd == bad_socket) continue;
        int fl = fcntl(fd, F_GETFL);
        fcntl(fd, F_SETFL, fl | O_NONBLOCK);
#endif
        int r = ::connect(fd, a->ai_addr, a->ai_addrlen);
        bool ok = r == 0;
#ifdef _WIN32
        bool pending = !ok && WSAGetLastError() == WSAEWOULDBLOCK;
#else
        bool pending = !ok && errno == EINPROGRESS;
#endif
        if (pending && wait_fd(fd, POLLOUT, mono_ms() + timeout_ms)) {
            int e = 0; socklen_t l = sizeof e;
            getsockopt(fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&e), &l);
            ok = e == 0;
        }
#ifdef _WIN32
        if (!nonblocking(fd, 0)) ok = false;
#else
        fcntl(fd, F_SETFL, fl);
#endif
        if (ok) break;
        close_socket(fd); fd = bad_socket;
    }
    freeaddrinfo(res);
    if (fd == bad_socket) { err = "connect_failed"; return nullptr; }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof one);
    SSL* ssl = SSL_new(ctx_);
#ifdef _WIN32
    // OpenSSL exposes an int even on Win64. Reject unrepresentable sockets.
    if (!ssl || fd > INT_MAX || !SSL_set_fd(ssl, int(fd))) {
        SSL_free(ssl);
        close_socket(fd);
        return nullptr;
    }
#else
    SSL_set_fd(ssl, fd);
#endif
    if (!handshake(ssl, fd, false, timeout_ms)) { SSL_free(ssl); close_socket(fd); err = "tls_failed"; return nullptr; }
    return std::make_unique<TlsConn>(fd, ssl, false);
}

} // namespace fidenne
