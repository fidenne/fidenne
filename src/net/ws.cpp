// SPDX-License-Identifier: Apache-2.0
#include "ws.hpp"
#include "../common/util.hpp"

#include <cerrno>
#include <cstring>
#include <openssl/sha.h>

namespace fidenne {

namespace {

constexpr const char* kGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

std::string lower(std::string s) { for (auto& c : s) c = char(std::tolower(static_cast<unsigned char>(c))); return s; }

std::string accept_key(const std::string& key) {
    std::string s = key + kGuid;
    unsigned char d[20];
    SHA1(reinterpret_cast<const unsigned char*>(s.data()), s.size(), d);
    return base64_std(d, 20);
}

// Reads the HTTP head (up to 8 KiB) byte by byte so nothing after it is consumed.
bool read_head(ByteStream& c, std::string& head) {
    head.clear();
    char ch;
    while (head.size() < 8192) {
        if (c.read(&ch, 1) != 1) return false;
        head += ch;
        if (head.size() >= 4 && head.compare(head.size() - 4, 4, "\r\n\r\n") == 0) return true;
    }
    return false;
}

struct Head { std::string start; std::vector<std::pair<std::string, std::string>> h; };

bool parse_head(const std::string& s, Head& out) {
    size_t p = s.find("\r\n");
    if (p == std::string::npos) return false;
    out.start = s.substr(0, p);
    size_t i = p + 2;
    while (i < s.size()) {
        size_t e = s.find("\r\n", i);
        if (e == std::string::npos || e == i) break;
        std::string line = s.substr(i, e - i);
        size_t c = line.find(':');
        if (c == std::string::npos) return false;
        out.h.push_back({lower(trim(line.substr(0, c))), trim(line.substr(c + 1))});
        if (out.h.size() > 32) return false;
        i = e + 2;
    }
    return true;
}

std::string get(const Head& h, const char* k) {
    for (auto& kv : h.h) if (kv.first == k) return kv.second;
    return "";
}

bool has_token(const std::string& list, const std::string& tok) {
    size_t i = 0;
    while (i <= list.size()) {
        size_t e = list.find(',', i);
        if (e == std::string::npos) e = list.size();
        if (lower(trim(list.substr(i, e - i))) == lower(tok)) return true;
        i = e + 1;
    }
    return false;
}

void reply(ByteStream& c, const char* status) {
    std::string r = std::string("HTTP/1.1 ") + status + "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    c.write_all(r.data(), r.size());
}

} // namespace

bool WsConn::server_handshake(ByteStream& c, std::string& path_out, std::string& proto_out) {
    std::string raw;
    if (!read_head(c, raw)) return false;
    Head h;
    if (!parse_head(raw, h)) { reply(c, "400 Bad Request"); return false; }
    // GET /control HTTP/1.1
    if (h.start.rfind("GET ", 0) != 0 || h.start.size() < 14 || h.start.compare(h.start.size() - 9, 9, " HTTP/1.1") != 0) {
        reply(c, "400 Bad Request"); return false;
    }
    std::string path = h.start.substr(4, h.start.size() - 13);
    std::string want;
    if (path == "/control") want = "fidenne-core.1";
    else if (path == "/stream") want = "fidenne-stream.1";
    else { reply(c, "404 Not Found"); return false; }
    if (!has_token(get(h, "upgrade"), "websocket") || !has_token(get(h, "connection"), "upgrade") ||
        get(h, "sec-websocket-version") != "13") { reply(c, "400 Bad Request"); return false; }
    std::string key = get(h, "sec-websocket-key");
    auto kb = base64url_decode([&] { std::string k = key; for (auto& ch : k) { if (ch == '+') ch = '-'; else if (ch == '/') ch = '_'; } while (!k.empty() && k.back() == '=') k.pop_back(); return k; }());
    if (!kb || kb->size() != 16) { reply(c, "400 Bad Request"); return false; }
    if (!has_token(get(h, "sec-websocket-protocol"), want)) { reply(c, "400 Bad Request"); return false; }
    std::string r = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                    "Sec-WebSocket-Accept: " + accept_key(key) + "\r\nSec-WebSocket-Protocol: " + want + "\r\n\r\n";
    if (!c.write_all(r.data(), r.size())) return false;
    path_out = path;
    proto_out = want;
    return true;
}

bool WsConn::client_handshake(ByteStream& c, const std::string& host, const std::string& path, const std::string& proto) {
    Bytes kb = random_bytes(16);
    std::string key = base64_std(kb.data(), kb.size());
    std::string req = "GET " + path + " HTTP/1.1\r\nHost: " + host + "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                      "Sec-WebSocket-Key: " + key + "\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Protocol: " + proto + "\r\n\r\n";
    if (!c.write_all(req.data(), req.size())) return false;
    std::string raw;
    if (!read_head(c, raw)) return false;
    Head h;
    if (!parse_head(raw, h) || h.start.rfind("HTTP/1.1 101", 0) != 0) return false;
    return get(h, "sec-websocket-accept") == accept_key(key) && get(h, "sec-websocket-protocol") == proto;
}

bool WsConn::read_exact(void* p, size_t n) {
    size_t got = 0;
    while (got < n) {
        errno = 0;
        int r = c_.read(static_cast<char*>(p) + got, n - got);
        if (r <= 0) { timed_out_ = (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)); return false; }
        got += size_t(r);
    }
    return true;
}

bool WsConn::send_frame(uint8_t op, const void* p, size_t n) {
    uint8_t h[14];
    size_t hl = 0;
    h[hl++] = uint8_t(0x80 | op);
    uint8_t mask_bit = server_ ? 0 : 0x80;
    if (n < 126) h[hl++] = uint8_t(mask_bit | n);
    else if (n <= 0xFFFF) { h[hl++] = uint8_t(mask_bit | 126); h[hl++] = uint8_t(n >> 8); h[hl++] = uint8_t(n); }
    else { h[hl++] = uint8_t(mask_bit | 127); for (int i = 7; i >= 0; --i) h[hl++] = uint8_t(uint64_t(n) >> (8 * i)); }
    std::string frame(reinterpret_cast<char*>(h), hl);
    if (server_) {
        frame.append(static_cast<const char*>(p), n);
    } else {
        Bytes m = random_bytes(4);
        frame.append(reinterpret_cast<char*>(m.data()), 4);
        size_t base = frame.size();
        frame.append(static_cast<const char*>(p), n);
        for (size_t i = 0; i < n; ++i) frame[base + i] = char(frame[base + i] ^ m[i & 3]);
    }
    return c_.write_all(frame.data(), frame.size());
}

bool WsConn::send_close(uint16_t code) {
    if (closed_) return true;
    closed_ = true;
    uint8_t b[2] = {uint8_t(code >> 8), uint8_t(code)};
    return send_frame(0x8, b, 2);
}

WsConn::Op WsConn::recv(std::string& out, size_t max_len) {
    out.clear();
    int msg_op = -1;
    for (;;) {
        uint8_t h[2];
        if (!read_exact(h, 2)) return timed_out_ ? Op::Timeout : Op::Error;
        bool fin = h[0] & 0x80;
        uint8_t op = h[0] & 0x0F;
        if (h[0] & 0x70) { send_close(1002); return Op::Error; }
        bool masked = h[1] & 0x80;
        if (masked != server_) { send_close(1002); return Op::Error; }   // client->server must mask; server->client must not
        uint64_t len = h[1] & 0x7F;
        if (len == 126) { uint8_t e[2]; if (!read_exact(e, 2)) return Op::Error; len = uint64_t(e[0]) << 8 | e[1]; if (len < 126) return Op::Error; }
        else if (len == 127) { uint8_t e[8]; if (!read_exact(e, 8)) return Op::Error; len = 0; for (int i = 0; i < 8; ++i) len = len << 8 | e[i]; if (len >> 63 || len <= 0xFFFF) return Op::Error; }
        uint8_t mk[4] = {0, 0, 0, 0};
        if (masked && !read_exact(mk, 4)) return Op::Error;
        bool control = op & 0x08;
        if (control && (len > 125 || !fin)) { send_close(1002); return Op::Error; }
        if (!control && out.size() + len > max_len) { send_close(1009); return Op::Error; }
        std::string payload(size_t(len), '\0');
        if (len && !read_exact(payload.data(), size_t(len))) return Op::Error;
        if (masked) for (size_t i = 0; i < payload.size(); ++i) payload[i] = char(payload[i] ^ mk[i & 3]);
        if (op == 0x9) { send_frame(0xA, payload.data(), payload.size()); continue; }
        if (op == 0xA) continue;
        if (op == 0x8) { send_close(1000); return Op::Close; }
        if (op == 0x0) { if (msg_op < 0) { send_close(1002); return Op::Error; } }
        else if (op == 0x1 || op == 0x2) { if (msg_op >= 0) { send_close(1002); return Op::Error; } msg_op = op; }
        else { send_close(1002); return Op::Error; }
        out += payload;
        if (fin) {
            if (msg_op == 0x1 && !utf8_valid(out)) { send_close(1007); return Op::Error; }
            return msg_op == 0x1 ? Op::Text : Op::Binary;
        }
    }
}

} // namespace fidenne
