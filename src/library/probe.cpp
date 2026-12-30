// SPDX-License-Identifier: GPL-3.0-only
#include "probe.hpp"
#include "../common/util.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>

#include "dr_wav.h"
#include "platform/files.hpp"
#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fidenne {

#ifdef FIDENNE_TEST_HOOKS
int64_t probe_test_fail_from = -1;
#endif

namespace {

constexpr size_t kMaxTagBlock = 4u << 20;     // 4 MiB tag / comment block
constexpr size_t kMaxArt = 16u << 20;         // 16 MiB embedded picture
constexpr size_t kMaxText = 1024;             // stored text field bytes

struct File {
    int fd = -1;
    int64_t size = 0;
    // The disk did not give what it has: nothing that was read says anything about the file then (probe_file). A file that
    // became shorter meanwhile is no such error.
    mutable bool io_error = false;
    explicit File(const std::string& p) {
        fd = fileops::open(p.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) { io_error = errno != EACCES && errno != EPERM && errno != ENOENT && errno != ELOOP; return; }
        fileops::FileStat st{};
        io_error = fileops::fstat(fd, &st) != 0;
        if (!io_error && S_ISREG(st.st_mode)) size = st.st_size; else { fileops::close(fd); fd = -1; }
    }
    ~File() { if (fd >= 0) fileops::close(fd); }
    bool read(int64_t off, void* buf, size_t n) const {
        if (off < 0 || off > size || int64_t(n) > size - off) return false;
#ifdef FIDENNE_TEST_HOOKS
        if (probe_test_fail_from >= 0 && off + int64_t(n) > probe_test_fail_from) { io_error = true; return false; }
#endif
        size_t got = 0;
        while (got < n) {
            ssize_t r = fileops::pread(fd, static_cast<char*>(buf) + got, n - got, off + int64_t(got));
            if (r < 0 && errno == EINTR) continue;
            if (r < 0) io_error = true;
            if (r <= 0) return false;
            got += size_t(r);
        }
        return true;
    }
    bool read_vec(int64_t off, size_t n, std::vector<uint8_t>& out) const {
        // Check the range before allocating: a length taken from a header can be
        // anything, and must never size a buffer past the end of the file.
        if (off < 0 || off > size || n > uint64_t(size - off)) { out.clear(); return false; }
        out.resize(n);
        return read(off, out.data(), n);
    }
};

uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
uint32_t be24(const uint8_t* p) { return uint32_t(p[0]) << 16 | uint32_t(p[1]) << 8 | p[2]; }
uint16_t be16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }
uint32_t le32(const uint8_t* p) { return uint32_t(p[3]) << 24 | uint32_t(p[2]) << 16 | uint32_t(p[1]) << 8 | p[0]; }
uint64_t le64(const uint8_t* p) { return uint64_t(le32(p + 4)) << 32 | le32(p); }
uint64_t be64(const uint8_t* p) { return uint64_t(be32(p)) << 32 | be32(p + 4); }

std::string text(std::string_view s) { return utf8_sanitize(s, kMaxText); }

int leading_int(const std::string& s) {
    int v = 0; size_t i = 0;
    while (i < s.size() && s[i] == ' ') ++i;
    size_t start = i;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9' && i - start < 6) v = v * 10 + (s[i++] - '0');
    return v;
}

void add_credit(ProbeResult& r, const char* role, const std::string& v) {
    if (v.empty()) return;
    std::string item = std::string(role) + ": " + v;
    if (r.credits.size() + item.size() + 2 > kMaxText) return;
    if (!r.credits.empty()) r.credits += "; ";
    r.credits += item;
}

void set_if_empty(std::string& dst, const std::string& v) { if (dst.empty() && !v.empty()) dst = v; }

void take_art(ProbeResult& r, const uint8_t* p, size_t n, const std::string& mime, bool front) {
    if (n == 0 || n > kMaxArt) return;
    if (!r.art.empty() && !front) return;
    r.art.assign(p, p + n);
    r.art_mime = mime;
}

std::string guess_mime(const uint8_t* p, size_t n) {
    if (n >= 3 && p[0] == 0xFF && p[1] == 0xD8 && p[2] == 0xFF) return "image/jpeg";
    if (n >= 8 && !std::memcmp(p, "\x89PNG\r\n\x1a\n", 8)) return "image/png";
    return "";
}

// ---------------- Vorbis comments ----------------
void vorbis_field(ProbeResult& r, std::string key, const std::string& val) {
    for (auto& c : key) c = char(std::toupper(static_cast<unsigned char>(c)));
    std::string v = text(val);
    if (key == "TITLE") set_if_empty(r.title, v);
    else if (key == "ARTIST") set_if_empty(r.artist, v);
    else if (key == "ALBUM") set_if_empty(r.album, v);
    else if (key == "ALBUMARTIST" || key == "ALBUM ARTIST" || key == "ALBUM_ARTIST") set_if_empty(r.album_artist, v);
    else if (key == "TRACKNUMBER") { if (!r.track_no) r.track_no = leading_int(v); }
    else if (key == "DISCNUMBER") { if (!r.disc_no) r.disc_no = leading_int(v); }
    else if (key == "DATE" || key == "YEAR") set_if_empty(r.year, v.substr(0, 10));
    else if (key == "ISRC") set_if_empty(r.isrc, v.substr(0, 32));
    else if (key == "MUSICBRAINZ_TRACKID") set_if_empty(r.musicbrainz_id, v.substr(0, 64));
    else if (key == "COMPOSER") add_credit(r, "composer", v);
    else if (key == "LYRICIST") add_credit(r, "lyricist", v);
    else if (key == "PERFORMER") add_credit(r, "performer", v);
    else if (key == "CONDUCTOR") add_credit(r, "conductor", v);
}

bool parse_vorbis_comment(ProbeResult& r, const uint8_t* p, size_t n) {
    size_t o = 0;
    if (n < 8) return false;
    uint32_t vlen = le32(p); o = 4;
    if (vlen > n - o) return false;
    o += vlen;
    if (n - o < 4) return false;
    uint32_t count = le32(p + o); o += 4;
    if (count > 4096) return false;
    for (uint32_t i = 0; i < count; ++i) {
        if (n - o < 4) return false;
        uint32_t len = le32(p + o); o += 4;
        if (len > n - o) return false;
        std::string_view e(reinterpret_cast<const char*>(p + o), len);
        o += len;
        size_t eq = e.find('=');
        if (eq == std::string_view::npos || eq == 0 || eq > 64) continue;
        vorbis_field(r, std::string(e.substr(0, eq)), std::string(e.substr(eq + 1)));
    }
    return true;
}

// FLAC PICTURE block (also METADATA_BLOCK_PICTURE base64 is not handled).
void parse_flac_picture(ProbeResult& r, const uint8_t* p, size_t n) {
    size_t o = 0;
    auto need = [&](size_t k) { return n - o >= k; };
    if (!need(8)) return;
    uint32_t type = be32(p); o = 4;
    uint32_t mlen = be32(p + o); o += 4;
    if (mlen > 64 || !need(mlen)) return;
    std::string mime(reinterpret_cast<const char*>(p + o), mlen); o += mlen;
    if (!need(4)) return;
    uint32_t dlen = be32(p + o); o += 4;
    if (dlen > 65536 || !need(dlen)) return;
    o += dlen;
    if (!need(20)) return;
    o += 16;
    uint32_t len = be32(p + o); o += 4;
    if (len > n - o) return;
    std::string m = guess_mime(p + o, len);
    if (m.empty()) return;
    take_art(r, p + o, len, m, type == 3);
}

// ---------------- ID3v2 ----------------
std::string decode_id3_text(uint8_t enc, const uint8_t* p, size_t n) {
    std::string out;
    if (enc == 0) {  // ISO-8859-1
        for (size_t i = 0; i < n && p[i]; ++i) {
            uint8_t c = p[i];
            if (c < 0x80) out += char(c); else { out += char(0xC0 | (c >> 6)); out += char(0x80 | (c & 0x3F)); }
        }
    } else if (enc == 3) {
        size_t z = 0; while (z < n && p[z]) ++z;
        out.assign(reinterpret_cast<const char*>(p), z);
    } else if (enc == 1 || enc == 2) {
        bool be = (enc == 2);
        size_t i = 0;
        if (enc == 1 && n >= 2) {
            if (p[0] == 0xFF && p[1] == 0xFE) { be = false; i = 2; }
            else if (p[0] == 0xFE && p[1] == 0xFF) { be = true; i = 2; }
        }
        for (; i + 1 < n; i += 2) {
            uint32_t u = be ? (p[i] << 8 | p[i+1]) : (p[i+1] << 8 | p[i]);
            if (u == 0) break;
            if (u >= 0xD800 && u <= 0xDBFF && i + 3 < n) {
                uint32_t lo = be ? (p[i+2] << 8 | p[i+3]) : (p[i+3] << 8 | p[i+2]);
                if (lo >= 0xDC00 && lo <= 0xDFFF) { u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00); i += 2; }
                else u = 0xFFFD;
            } else if (u >= 0xD800 && u <= 0xDFFF) u = 0xFFFD;
            if (u < 0x80) out += char(u);
            else if (u < 0x800) { out += char(0xC0 | (u >> 6)); out += char(0x80 | (u & 0x3F)); }
            else if (u < 0x10000) { out += char(0xE0 | (u >> 12)); out += char(0x80 | ((u >> 6) & 0x3F)); out += char(0x80 | (u & 0x3F)); }
            else { out += char(0xF0 | (u >> 18)); out += char(0x80 | ((u >> 12) & 0x3F)); out += char(0x80 | ((u >> 6) & 0x3F)); out += char(0x80 | (u & 0x3F)); }
        }
    }
    return text(out);
}

// Length of an encoded NUL-terminated string (including terminator).
size_t id3_str_len(uint8_t enc, const uint8_t* p, size_t n) {
    if (enc == 1 || enc == 2) {
        for (size_t i = 0; i + 1 < n; i += 2) if (!p[i] && !p[i+1]) return i + 2;
        return n;
    }
    for (size_t i = 0; i < n; ++i) if (!p[i]) return i + 1;
    return n;
}

std::vector<uint8_t> unsync(const uint8_t* p, size_t n) {
    std::vector<uint8_t> o; o.reserve(n);
    for (size_t i = 0; i < n; ++i) { o.push_back(p[i]); if (p[i] == 0xFF && i + 1 < n && p[i+1] == 0) ++i; }
    return o;
}

void id3_frame(ProbeResult& r, const std::string& id, const uint8_t* p, size_t n) {
    if (n == 0) return;
    auto t = [&]() { return decode_id3_text(p[0], p + 1, n - 1); };
    if (id == "TIT2" || id == "TT2") set_if_empty(r.title, t());
    else if (id == "TPE1" || id == "TP1") set_if_empty(r.artist, t());
    else if (id == "TALB" || id == "TAL") set_if_empty(r.album, t());
    else if (id == "TPE2" || id == "TP2") set_if_empty(r.album_artist, t());
    else if (id == "TRCK" || id == "TRK") { if (!r.track_no) r.track_no = leading_int(t()); }
    else if (id == "TPOS" || id == "TPA") { if (!r.disc_no) r.disc_no = leading_int(t()); }
    else if (id == "TSRC") set_if_empty(r.isrc, t().substr(0, 32));
    else if (id == "TDRC" || id == "TYER" || id == "TYE") set_if_empty(r.year, t().substr(0, 10));
    else if (id == "TCOM") add_credit(r, "composer", t());
    else if (id == "TEXT") add_credit(r, "lyricist", t());
    else if (id == "TPE3") add_credit(r, "conductor", t());
    else if (id == "TXXX") {
        uint8_t enc = p[0];
        size_t dl = id3_str_len(enc, p + 1, n - 1);
        std::string desc = decode_id3_text(enc, p + 1, dl);
        if (1 + dl <= n && desc == "MusicBrainz Track Id")
            set_if_empty(r.musicbrainz_id, decode_id3_text(enc, p + 1 + dl, n - 1 - dl).substr(0, 64));
    } else if (id == "APIC") {
        uint8_t enc = p[0];
        size_t o = 1;
        size_t ml = id3_str_len(0, p + o, n - o);
        o += ml;
        if (o >= n) return;
        uint8_t ptype = p[o++];
        o += id3_str_len(enc, p + o, n - o);
        if (o >= n) return;
        std::string m = guess_mime(p + o, n - o);
        if (!m.empty()) take_art(r, p + o, n - o, m, ptype == 3);
    } else if (id == "PIC") {
        if (n < 6) return;
        uint8_t enc = p[0];
        uint8_t ptype = p[4];
        size_t o = 5 + id3_str_len(enc, p + 5, n - 5);
        if (o >= n) return;
        std::string m = guess_mime(p + o, n - o);
        if (!m.empty()) take_art(r, p + o, n - o, m, ptype == 3);
    }
}

// Parses an ID3v2 tag at offset. Returns total tag length (0 if none).
int64_t parse_id3v2(ProbeResult& r, const File& f, int64_t off) {
    uint8_t h[10];
    if (!f.read(off, h, 10) || std::memcmp(h, "ID3", 3) != 0) return 0;
    uint8_t ver = h[3], flags = h[5];
    if (ver < 2 || ver > 4) return 0;
    if ((h[6] | h[7] | h[8] | h[9]) & 0x80) return 0;
    uint32_t size = (h[6] << 21) | (h[7] << 14) | (h[8] << 7) | h[9];
    int64_t total = 10 + int64_t(size) + ((flags & 0x10) ? 10 : 0);
    if (size == 0 || size > kMaxArt + kMaxTagBlock) return total;
    std::vector<uint8_t> raw;
    if (!f.read_vec(off + 10, size, raw)) return total;
    std::vector<uint8_t> body = (ver < 4 && (flags & 0x80)) ? unsync(raw.data(), raw.size()) : std::move(raw);
    size_t o = 0;
    if ((flags & 0x40) && ver >= 3) {  // extended header
        if (body.size() < 4) return total;
        uint32_t es = (ver == 4) ? ((body[0] << 21) | (body[1] << 14) | (body[2] << 7) | body[3]) : be32(body.data()) + 4;
        if (es > body.size()) return total;
        o = es;
    }
    while (o < body.size()) {
        if (ver == 2) {
            if (body.size() - o < 6 || body[o] == 0) break;
            std::string id(reinterpret_cast<char*>(&body[o]), 3);
            uint32_t fs = be24(&body[o + 3]);
            o += 6;
            if (fs > body.size() - o) break;
            id3_frame(r, id, &body[o], fs);
            o += fs;
        } else {
            if (body.size() - o < 10 || body[o] == 0) break;
            std::string id(reinterpret_cast<char*>(&body[o]), 4);
            uint32_t fs = (ver == 4) ? ((body[o+4] << 21) | (body[o+5] << 14) | (body[o+6] << 7) | body[o+7]) : be32(&body[o + 4]);
            uint16_t fflags = be16(&body[o + 8]);
            o += 10;
            if (fs > body.size() - o) break;
            const uint8_t* fp = &body[o];
            size_t fn = fs;
            std::vector<uint8_t> tmp;
            if (ver == 4) {
                if (fflags & 0x0001) { if (fn < 4) { o += fs; continue; } fp += 4; fn -= 4; }  // data length indicator
                if (fflags & 0x0002) { tmp = unsync(fp, fn); fp = tmp.data(); fn = tmp.size(); }
                if (fflags & 0x000C) { o += fs; continue; }  // compressed / encrypted: skip
            } else if (fflags & 0x00C0) { o += fs; continue; }
            id3_frame(r, id, fp, fn);
            o += fs;
        }
    }
    return total;
}

void parse_id3v1(ProbeResult& r, const File& f) {
    if (f.size < 128) return;
    uint8_t b[128];
    if (!f.read(f.size - 128, b, 128) || std::memcmp(b, "TAG", 3) != 0) return;
    auto s = [&](int o, int n) { return decode_id3_text(0, b + o, size_t(n)); };
    set_if_empty(r.title, s(3, 30)); set_if_empty(r.artist, s(33, 30)); set_if_empty(r.album, s(63, 30));
    set_if_empty(r.year, s(93, 4));
    if (!r.track_no && b[125] == 0 && b[126]) r.track_no = b[126];
}

// ---------------- FLAC ----------------
bool probe_flac(ProbeResult& r, const File& f, int64_t start) {
    uint8_t m[4];
    if (!f.read(start, m, 4) || std::memcmp(m, "fLaC", 4) != 0) return false;
    int64_t o = start + 4;
    bool last = false, have_info = false;
    int blocks = 0;
    while (!last) {
        if (++blocks > 1024) return false;
        uint8_t h[4];
        if (!f.read(o, h, 4)) return false;
        last = h[0] & 0x80;
        int type = h[0] & 0x7F;
        uint32_t len = be24(h + 1);
        o += 4;
        if (o + len > f.size) return false;
        if (type == 0) {
            if (len < 34) return false;
            uint8_t s[34];
            if (!f.read(o, s, 34)) return false;
            uint32_t sr = (s[10] << 12) | (s[11] << 4) | (s[12] >> 4);
            int ch = ((s[12] >> 1) & 7) + 1;
            int bps = (((s[12] & 1) << 4) | (s[13] >> 4)) + 1;
            uint64_t total = (uint64_t(s[13] & 0x0F) << 32) | be32(s + 14);
            if (sr == 0) return false;
            r.sample_rate_hz = sr; r.channels = ch; r.bit_depth = bps;
            r.duration_ms = int64_t(total * 1000 / sr);
            have_info = true;
        } else if (type == 4 && len <= kMaxTagBlock) {
            std::vector<uint8_t> b;
            if (f.read_vec(o, len, b)) parse_vorbis_comment(r, b.data(), b.size());
        } else if (type == 6 && len <= kMaxArt) {
            std::vector<uint8_t> b;
            if (f.read_vec(o, len, b)) parse_flac_picture(r, b.data(), b.size());
        } else if (type == 127) return false;
        o += len;
    }
    if (!have_info) return false;
    r.codec = "flac"; r.is_lossless = true; r.is_pcm_int = true;
    r.audio_offset = o;
    r.audio_bytes = f.size - o;
    return true;
}

// ---------------- MP3 ----------------
struct Mp3Hdr { int version; int layer; int bitrate; int sr; int channels; int frame_len; int spf; };

bool mp3_header(const uint8_t* h, Mp3Hdr& o) {
    if (h[0] != 0xFF || (h[1] & 0xE0) != 0xE0) return false;
    int ver_bits = (h[1] >> 3) & 3;      // 0: 2.5, 2: 2, 3: 1
    int layer_bits = (h[1] >> 1) & 3;    // 1: layer3
    int br_idx = h[2] >> 4, sr_idx = (h[2] >> 2) & 3, pad = (h[2] >> 1) & 1;
    if (ver_bits == 1 || layer_bits != 1 || br_idx == 0 || br_idx == 15 || sr_idx == 3) return false;
    static const int br_v1[] = {0,32,40,48,56,64,80,96,112,128,160,192,224,256,320};
    static const int br_v2[] = {0,8,16,24,32,40,48,56,64,80,96,112,128,144,160};
    static const int sr_v1[] = {44100,48000,32000};
    o.version = ver_bits == 3 ? 1 : (ver_bits == 2 ? 2 : 25);
    o.layer = 3;
    o.bitrate = (o.version == 1 ? br_v1[br_idx] : br_v2[br_idx]) * 1000;
    o.sr = sr_v1[sr_idx] / (o.version == 1 ? 1 : (o.version == 2 ? 2 : 4));
    o.channels = ((h[3] >> 6) == 3) ? 1 : 2;
    o.spf = o.version == 1 ? 1152 : 576;
    o.frame_len = (o.spf / 8) * o.bitrate / o.sr + pad;
    return o.frame_len > 4;
}

bool probe_mp3(ProbeResult& r, const File& f, int64_t start) {
    int64_t end = f.size;
    { uint8_t t[3]; if (f.size >= 128 && f.read(f.size - 128, t, 3) && !std::memcmp(t, "TAG", 3)) end -= 128; }
    // find first frame within 64 KiB of the tag end, confirmed by the following frame
    std::vector<uint8_t> buf;
    if (start < 0 || start >= end) return false;   // ID3 tag claims to run past the file
    size_t want = size_t(std::min<int64_t>(65536 + 4096, end - start));
    if (want < 4 || !f.read_vec(start, want, buf)) return false;
    for (size_t i = 0; i + 4 <= buf.size() && i < 65536; ++i) {
        Mp3Hdr h{};
        if (!mp3_header(&buf[i], h)) continue;
        size_t nx = i + size_t(h.frame_len);
        Mp3Hdr h2{};
        if (nx + 4 <= buf.size() && !mp3_header(&buf[nx], h2)) continue;
        if (nx + 4 <= buf.size() && (h2.sr != h.sr || h2.version != h.version)) continue;
        r.codec = "mp3"; r.sample_rate_hz = h.sr; r.channels = h.channels; r.bit_depth = 0;
        r.audio_offset = start + int64_t(i);
        r.audio_bytes = end - r.audio_offset;
        // Xing / Info / VBRI
        int side = (h.version == 1) ? (h.channels == 1 ? 17 : 32) : (h.channels == 1 ? 9 : 17);
        size_t x = i + 4 + size_t(side);
        uint64_t frames = 0;
        const bool info = x + 8 <= buf.size() && (!std::memcmp(&buf[x], "Xing", 4) || !std::memcmp(&buf[x], "Info", 4));
        const bool vbri = !info && i + 36 + 18 <= buf.size() && !std::memcmp(&buf[i + 36], "VBRI", 4);
        if (info || vbri) {   // the first frame describes the file, it is no audio: programs write it anew
            r.fp_offset = r.audio_offset + h.frame_len; r.fp_bytes = end - r.fp_offset;
        }
        if (info) {
            uint32_t fl = be32(&buf[x + 4]);
            size_t q = x + 8;
            if ((fl & 1) && q + 4 <= buf.size()) { frames = be32(&buf[q]); q += 4; }
            if (fl & 2) q += 4;
            if ((fl & 4) && q + 100 <= buf.size() && frames) r.mp3_seek = "xing:" + std::to_string(frames) + ":" + to_hex(&buf[q], 100);
        } else if (vbri) {
            frames = be32(&buf[i + 36 + 14]);
        }
        if (frames) r.duration_ms = int64_t(frames * uint64_t(h.spf) * 1000 / uint64_t(h.sr));
        else if (h.bitrate) { r.duration_ms = r.audio_bytes * 8000 / h.bitrate; }
        if (r.mp3_seek.empty() && h.bitrate) r.mp3_seek = "cbr:" + std::to_string(h.bitrate);
        return true;
    }
    return false;
}

// ---------------- RIFF / AIFF tags (format via dr_wav) ----------------
void riff_info(ProbeResult& r, const uint8_t* p, size_t n) {
    size_t o = 4;  // after "INFO"
    while (o + 8 <= n) {
        std::string id(reinterpret_cast<const char*>(p + o), 4);
        uint32_t len = le32(p + o + 4);
        o += 8;
        if (len > n - o) break;
        std::string v = text(std::string_view(reinterpret_cast<const char*>(p + o), len));
        if (id == "INAM") set_if_empty(r.title, v);
        else if (id == "IART") set_if_empty(r.artist, v);
        else if (id == "IPRD") set_if_empty(r.album, v);
        else if (id == "ITRK" || id == "IPRT") { if (!r.track_no) r.track_no = leading_int(v); }
        else if (id == "ICRD") set_if_empty(r.year, v.substr(0, 10));
        o += len + (len & 1);
    }
}

void scan_chunks_for_tags(ProbeResult& r, const File& f, bool aiff) {
    uint8_t h[12];
    if (!f.read(0, h, 12)) return;
    int64_t o = 12;
    int guard = 0;
    while (o + 8 <= f.size && ++guard < 512) {
        uint8_t c[8];
        if (!f.read(o, c, 8)) return;
        uint64_t len = aiff ? be32(c + 4) : le32(c + 4);
        int64_t body = o + 8;
        if (int64_t(len) > f.size - body) len = uint64_t(f.size - body);
        if (!std::memcmp(c, "LIST", 4) && !aiff && len >= 4 && len <= kMaxTagBlock) {
            std::vector<uint8_t> b;
            if (f.read_vec(body, size_t(len), b) && !std::memcmp(b.data(), "INFO", 4)) riff_info(r, b.data(), b.size());
        } else if ((!std::memcmp(c, "id3 ", 4) || !std::memcmp(c, "ID3 ", 4))) {
            parse_id3v2(r, f, body);
        } else if (aiff && !std::memcmp(c, "COMM", 4) && len >= 18) {
            uint8_t b[6];   // channels, frames: the audio may be shorter than its chunk
            if (f.read(body, b, 6) && r.block_align > 0) {
                int64_t n = int64_t(be32(b + 2)) * r.block_align;
                if (n > 0 && n < r.audio_bytes) { r.fp_offset = r.audio_offset; r.fp_bytes = n; }
            }
        } else if (aiff && (!std::memcmp(c, "NAME", 4) || !std::memcmp(c, "AUTH", 4)) && len <= 4096) {
            std::vector<uint8_t> b;
            if (f.read_vec(body, size_t(len), b)) {
                std::string v = text(std::string_view(reinterpret_cast<const char*>(b.data()), b.size()));
                if (c[0] == 'N') set_if_empty(r.title, v); else set_if_empty(r.artist, v);
            }
        }
        o = body + int64_t(len) + int64_t(len & 1);
    }
}

// dr_wav reads through File, so that it cannot meet a read error, or fail to open the file, without File::io_error.
struct WavIn { const File& f; int64_t at = 0; };
size_t wav_read(void* u, void* out, size_t n) {
    auto& w = *static_cast<WavIn*>(u);
    n = size_t(std::min<int64_t>(int64_t(std::min<size_t>(n, 1u << 30)), std::max<int64_t>(0, w.f.size - w.at)));
    if (n == 0 || !w.f.read(w.at, out, n)) return 0;
    w.at += int64_t(n);
    return n;
}
drwav_bool32 wav_seek(void* u, int off, drwav_seek_origin from) {
    auto& w = *static_cast<WavIn*>(u);
    int64_t to = (from == DRWAV_SEEK_SET ? 0 : from == DRWAV_SEEK_CUR ? w.at : w.f.size) + off;
    if (to < 0) return DRWAV_FALSE;
    w.at = to;
    return DRWAV_TRUE;
}
drwav_bool32 wav_tell(void* u, drwav_int64* at) { *at = static_cast<WavIn*>(u)->at; return DRWAV_TRUE; }

bool probe_wav_aiff(ProbeResult& r, const File& f, bool aiff) {
    drwav w;
    WavIn in{f};
    if (!drwav_init(&w, wav_read, wav_seek, wav_tell, &in, nullptr)) return false;
    r.codec = aiff ? "aiff" : "wav";
    r.sample_rate_hz = w.sampleRate; r.channels = w.channels; r.bit_depth = w.bitsPerSample;
    r.is_lossless = true;
    r.is_float = (w.translatedFormatTag == DR_WAVE_FORMAT_IEEE_FLOAT);
    r.is_pcm_int = (w.translatedFormatTag == DR_WAVE_FORMAT_PCM);
    r.audio_offset = int64_t(w.dataChunkDataPos);
    r.audio_bytes = int64_t(w.dataChunkDataSize);
    r.block_align = int(w.fmt.blockAlign);
    if (r.block_align <= 0 && w.channels && w.bitsPerSample) r.block_align = int(w.channels * ((w.bitsPerSample + 7) / 8));
    if (w.sampleRate) r.duration_ms = int64_t(w.totalPCMFrameCount * 1000 / w.sampleRate);
    drwav_uninit(&w);
    scan_chunks_for_tags(r, f, aiff);
    return r.sample_rate_hz > 0 && r.channels > 0;
}

// ---------------- MP4 (ALAC / AAC) ----------------
struct Mp4Ctx { const File& f; ProbeResult& r; int depth = 0; bool found_codec = false; };

void mp4_ilst_item(Mp4Ctx& c, const uint8_t* name, int64_t off, int64_t len) {
    // children: 'data' (and for '----': 'mean','name')
    int64_t o = off, end = off + len;
    std::string freeform_name;
    while (o + 8 <= end) {
        uint8_t h[8];
        if (!c.f.read(o, h, 8)) return;
        uint64_t sz = be32(h);
        if (sz < 8 || int64_t(sz) > end - o) return;
        int64_t body = o + 8, blen = int64_t(sz) - 8;
        if (!std::memcmp(h + 4, "name", 4) && blen > 4 && blen < 256) {
            std::vector<uint8_t> b; c.f.read_vec(body + 4, size_t(blen - 4), b);
            freeform_name.assign(b.begin(), b.end());
        } else if (!std::memcmp(h + 4, "data", 4) && blen >= 8) {
            uint8_t dh[8]; c.f.read(body, dh, 8);
            uint32_t type = be32(dh) & 0xFFFFFF;
            int64_t plen = blen - 8;
            if (!std::memcmp(name, "covr", 4)) {
                if (plen > 0 && size_t(plen) <= kMaxArt) {
                    std::vector<uint8_t> b;
                    if (c.f.read_vec(body + 8, size_t(plen), b)) {
                        std::string m = guess_mime(b.data(), b.size());
                        if (!m.empty()) take_art(c.r, b.data(), b.size(), m, true);
                    }
                }
            } else if (plen > 0 && plen <= 4096) {
                std::vector<uint8_t> b; c.f.read_vec(body + 8, size_t(plen), b);
                std::string v = (type == 1) ? text(std::string_view(reinterpret_cast<const char*>(b.data()), b.size())) : "";
                if (!std::memcmp(name, "\xa9nam", 4)) set_if_empty(c.r.title, v);
                else if (!std::memcmp(name, "\xa9" "ART", 4)) set_if_empty(c.r.artist, v);
                else if (!std::memcmp(name, "\xa9" "alb", 4)) set_if_empty(c.r.album, v);
                else if (!std::memcmp(name, "aART", 4)) set_if_empty(c.r.album_artist, v);
                else if (!std::memcmp(name, "\xa9" "day", 4)) set_if_empty(c.r.year, v.substr(0, 10));
                else if (!std::memcmp(name, "\xa9wrt", 4)) add_credit(c.r, "composer", v);
                else if (!std::memcmp(name, "trkn", 4) && b.size() >= 4) { if (!c.r.track_no) c.r.track_no = be16(&b[2]); }
                else if (!std::memcmp(name, "disk", 4) && b.size() >= 4) { if (!c.r.disc_no) c.r.disc_no = be16(&b[2]); }
                else if (!std::memcmp(name, "----", 4)) {
                    if (freeform_name == "MusicBrainz Track Id") set_if_empty(c.r.musicbrainz_id, v.substr(0, 64));
                    else if (freeform_name == "ISRC") set_if_empty(c.r.isrc, v.substr(0, 32));
                }
            }
        }
        o += int64_t(sz);
    }
}

void mp4_walk(Mp4Ctx& c, int64_t off, int64_t end, const char* parent) {
    if (++c.depth > 12) { --c.depth; return; }
    int64_t o = off;
    int guard = 0;
    while (o + 8 <= end && ++guard < 4096) {
        uint8_t h[16];
        if (!c.f.read(o, h, 8)) break;
        uint64_t sz = be32(h);
        int64_t hdr = 8;
        if (sz == 1) { if (!c.f.read(o, h, 16)) break; sz = be64(h + 8); hdr = 16; }
        else if (sz == 0) sz = uint64_t(end - o);
        if (sz < uint64_t(hdr) || int64_t(sz) > end - o) break;
        const uint8_t* t = h + 4;
        int64_t body = o + hdr, blen = int64_t(sz) - hdr;
        auto is = [&](const char* s) { return !std::memcmp(t, s, 4); };
        if (is("moov") || is("trak") || is("mdia") || is("minf") || is("stbl") || is("udta") || is("ilst")) {
            mp4_walk(c, body, body + blen, std::string(reinterpret_cast<const char*>(t), 4).c_str());
        } else if (is("meta")) {
            mp4_walk(c, body + 4, body + blen, "meta");
        } else if (std::strcmp(parent, "ilst") == 0) {
            mp4_ilst_item(c, t, body, blen);
        } else if (is("mdat")) {
            if (blen > c.r.fp_bytes) { c.r.fp_offset = body; c.r.fp_bytes = blen; }
        } else if (is("mdhd") && blen >= 24 && !c.found_codec) {
            uint8_t b[32]; if (c.f.read(body, b, std::min<int64_t>(blen, 32))) {
                uint64_t ts, dur;
                if (b[0] == 1) { ts = be32(b + 20); dur = be64(b + 24); } else { ts = be32(b + 12); dur = be32(b + 16); }
                if (ts) c.r.duration_ms = int64_t(dur * 1000 / ts);
            }
        } else if (is("stsd") && blen >= 16 && !c.found_codec) {
            uint8_t b[8 + 8 + 28 + 64];
            int64_t n = std::min<int64_t>(blen, int64_t(sizeof b));
            if (!c.f.read(body, b, size_t(n)) || n < 8 + 36) { o += int64_t(sz); continue; }
            const uint8_t* e = b + 8;  // first sample entry: size(4) type(4)
            const uint8_t* et = e + 4;
            const uint8_t* a = e + 8;  // audio sample entry body
            int ch = be16(a + 16), bits = be16(a + 18);
            uint32_t sr = be32(a + 24) >> 16;
            if (!std::memcmp(et, "alac", 4)) {
                c.r.codec = "alac"; c.r.is_lossless = true;
                // inner 'alac' box carries the real config: size(4) 'alac'(4) ver(4) frameLength(4) compat(1) bitDepth(1) pb mb kb numCh(1) maxRun(2) maxFrame(4) avgBr(4) sampleRate(4)
                const uint8_t* in = a + 28;
                if (n >= int64_t((in - b) + 36) && !std::memcmp(in + 4, "alac", 4)) {
                    bits = in[17]; ch = in[21]; sr = be32(in + 32);
                }
                c.found_codec = true;
            } else if (!std::memcmp(et, "mp4a", 4)) {
                c.r.codec = "aac"; c.r.is_lossless = false; c.found_codec = true; bits = 0;
            }
            if (c.found_codec) { c.r.channels = ch; c.r.bit_depth = bits; c.r.sample_rate_hz = sr; }
        }
        o += int64_t(sz);
    }
    --c.depth;
}

bool probe_mp4(ProbeResult& r, const File& f) {
    uint8_t h[12];
    if (!f.read(0, h, 12) || std::memcmp(h + 4, "ftyp", 4) != 0) return false;
    Mp4Ctx c{f, r};
    mp4_walk(c, 0, f.size, "");
    return c.found_codec && r.sample_rate_hz > 0;
}

// ---------------- DSF / DFF ----------------
bool probe_dsf(ProbeResult& r, const File& f) {
    uint8_t h[28 + 52];
    if (!f.read(0, h, sizeof h) || std::memcmp(h, "DSD ", 4) || std::memcmp(h + 28, "fmt ", 4)) return false;
    uint64_t meta = le64(h + 20);
    const uint8_t* fm = h + 28;
    uint32_t ch = le32(fm + 24), sr = le32(fm + 28);
    uint64_t samples = le64(fm + 36);
    if (!sr || !ch || ch > 8) return false;
    r.codec = "dsf"; r.is_dsd = true; r.is_lossless = true;
    r.sample_rate_hz = sr; r.channels = int(ch); r.bit_depth = 1;
    r.duration_ms = int64_t(samples * 1000 / sr);
    r.audio_offset = 28 + 52 + 12;
    r.fp_offset = r.audio_offset;
    r.fp_bytes = (meta && int64_t(meta) > r.audio_offset && int64_t(meta) < f.size ? int64_t(meta) : f.size) - r.audio_offset;
    if (meta && int64_t(meta) < f.size) parse_id3v2(r, f, int64_t(meta));
    return true;
}

bool probe_dff(ProbeResult& r, const File& f) {
    uint8_t h[16];
    if (!f.read(0, h, 16) || std::memcmp(h, "FRM8", 4) || std::memcmp(h + 12, "DSD ", 4)) return false;
    int64_t end = std::min<int64_t>(f.size, 12 + int64_t(be64(h + 4)));
    int64_t o = 16;
    uint32_t sr = 0; int ch = 0; uint64_t data = 0;
    int guard = 0;
    while (o + 12 <= end && ++guard < 256) {
        uint8_t c[12];
        if (!f.read(o, c, 12)) break;
        uint64_t len = be64(c + 4);
        int64_t body = o + 12;
        if (int64_t(len) > end - body) len = uint64_t(end - body);
        if (!std::memcmp(c, "PROP", 4)) {
            int64_t p = body + 4, pe = body + int64_t(len);
            while (p + 12 <= pe) {
                uint8_t s[16];
                if (!f.read(p, s, 12)) break;
                uint64_t sl = be64(s + 4);
                if (int64_t(sl) > pe - p - 12) break;
                if (!std::memcmp(s, "FS  ", 4) && sl >= 4) { uint8_t v[4]; f.read(p + 12, v, 4); sr = be32(v); }
                if (!std::memcmp(s, "CHNL", 4) && sl >= 2) { uint8_t v[2]; f.read(p + 12, v, 2); ch = be16(v); }
                p += 12 + int64_t(sl) + int64_t(sl & 1);
            }
        } else if (!std::memcmp(c, "DSD ", 4)) {
            data = len; r.audio_offset = body;
            r.fp_offset = body; r.fp_bytes = int64_t(len);
        } else if (!std::memcmp(c, "ID3 ", 4)) {
            parse_id3v2(r, f, body);
        }
        o = body + int64_t(len) + int64_t(len & 1);
    }
    if (!sr || !ch) return false;
    r.codec = "dff"; r.is_dsd = true; r.is_lossless = true;
    r.sample_rate_hz = sr; r.channels = ch; r.bit_depth = 1;
    r.duration_ms = int64_t(data * 8 / uint64_t(ch) * 1000 / sr);
    return true;
}

std::string ext_of(const std::string& name) {
    size_t d = name.rfind('.');
    if (d == std::string::npos) return "";
    std::string e = name.substr(d + 1);
    for (auto& ch : e) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    return e;
}

void folder_art(ProbeResult& r, const std::string& path) {
    if (!r.art.empty()) return;
    size_t sl = path.rfind('/');
    if (sl == std::string::npos) return;
    std::string dir = path.substr(0, sl + 1);
    static const char* names[] = {"cover.jpg", "folder.jpg", "front.jpg", "cover.png", "folder.png", "Cover.jpg", "Folder.jpg"};
    for (const char* n : names) {
        auto b = read_file_bounded(dir + n, kMaxArt);
        if (!b) continue;
        std::string m = guess_mime(b->data(), b->size());
        if (m.empty()) continue;
        r.art = std::move(*b); r.art_mime = m;
        return;
    }
}

// Same recording, whatever its name, place and tags: format, length of the audio and three 32 KiB samples of it (all of it
// when it is short). A sample of silence, digital or encoded, proves nothing (telling_sample), so further places are read
// until three others were found; audio without any gives no fingerprint. Another rule needs another number in front ("fp2")
// and a new fp_version in open_library_db.
std::string audio_fingerprint(const ProbeResult& r, const File& f) {
    constexpr int64_t kBlock = 32 * 1024;
    int64_t off = r.fp_bytes > 0 ? r.fp_offset : r.audio_offset, len = r.fp_bytes > 0 ? r.fp_bytes : r.audio_bytes;
    if (off < 0 || len <= 0 || off > f.size || len > f.size - off) return "";
    if (r.codec == "mp3" && len > 32) {   // an APE tag behind the audio
        uint8_t t[32];
        if (f.read(off + len - 32, t, 32) && !std::memcmp(t, "APETAGEX", 8)) {
            int64_t tag = int64_t(le32(t + 12)) + ((le32(t + 20) & 0x80000000u) ? 32 : 0);
            if (tag < len) len -= tag;
        }
    }
    std::string head = "fp2|" + r.codec + "|" + std::to_string(r.sample_rate_hz) + "|" + std::to_string(r.channels) + "|" +
                       std::to_string(r.bit_depth) + "|" + std::to_string(len) + "|";
    std::vector<uint8_t> all(head.begin(), head.end()), b;
    int telling = 0;
    const bool whole = len <= 3 * kBlock;   // all of it is compared: equal means equal
    auto take = [&](int64_t at, int64_t n) {
        if (!f.read_vec(off + at, size_t(n), b)) return false;
        if (whole ? std::any_of(b.begin(), b.end(), [&](uint8_t x) { return x != b[0]; }) : telling_sample(b)) ++telling;
        all.insert(all.end(), b.begin(), b.end());
        return true;
    };
    if (whole) {
        if (!take(0, len)) return "";
    } else {
        for (int k : {0, 16, 8, 4, 12, 2, 6, 10, 14, 1, 3, 5, 7, 9, 11, 13, 15}) {   // sixteenths of the audio
            // An MP3 may begin with a frame that describes it and that was not known as one (probe_mp3): not a part of this.
            if (!take(k == 0 && r.codec == "mp3" ? 2048 : (len - kBlock) / 16 * k, kBlock)) return "";
            if (telling == 3) break;
        }
    }
    return telling ? to_hex(sha256(all.data(), all.size())) : "";
}

} // namespace

bool telling_sample(const std::vector<uint8_t>& b) {
    if (b.size() < 4) return false;
    std::vector<uint32_t> w(b.size() - 3);
    for (size_t i = 0; i < w.size(); ++i) std::memcpy(&w[i], &b[i], 4);
    std::sort(w.begin(), w.end());
    return std::unique(w.begin(), w.end()) - w.begin() >= 128;
}

bool is_indexed_extension(const std::string& name) {
    static const char* exts[] = {"flac", "wav", "aif", "aiff", "aifc", "mp3", "m4a", "alac", "dsf", "dff"};
    std::string e = ext_of(name);
    for (const char* x : exts) if (e == x) return true;
    return false;
}

ProbeResult probe_file(const std::string& path, bool want_art) {
    ProbeResult r;
    File f(path);
    if (f.fd < 0) { r.error = f.io_error ? "read_failed" : "open_failed"; return r; }
    if (f.size < 12) { r.error = "too_small"; return r; }
    uint8_t m[12];
    if (!f.read(0, m, 12)) { r.error = f.io_error ? "read_failed" : "unrecognized_or_corrupt"; return r; }
    bool ok = false;
    // "ok" and "damaged" are both said only when every read worked.
    auto unread = [&] { if (f.io_error) { r = ProbeResult{}; r.error = "read_failed"; } return f.io_error; };
    if (!std::memcmp(m, "fLaC", 4)) ok = probe_flac(r, f, 0);
    else if (!std::memcmp(m, "ID3", 3)) {
        int64_t tl = parse_id3v2(r, f, 0);
        uint8_t m2[4];
        if (tl > 0 && f.read(tl, m2, 4) && !std::memcmp(m2, "fLaC", 4)) ok = probe_flac(r, f, tl);
        else ok = probe_mp3(r, f, tl);
        if (ok && r.codec == "mp3") parse_id3v1(r, f);
    }
    else if (!std::memcmp(m, "RIFF", 4) || !std::memcmp(m, "RF64", 4) || !std::memcmp(m, "BW64", 4)) ok = probe_wav_aiff(r, f, false);
    else if (!std::memcmp(m, "FORM", 4) && (!std::memcmp(m + 8, "AIFF", 4) || !std::memcmp(m + 8, "AIFC", 4))) ok = probe_wav_aiff(r, f, true);
    else if (!std::memcmp(m + 4, "ftyp", 4)) ok = probe_mp4(r, f);
    else if (!std::memcmp(m, "DSD ", 4)) ok = probe_dsf(r, f);
    else if (!std::memcmp(m, "FRM8", 4)) ok = probe_dff(r, f);
    else if (m[0] == 0xFF && (m[1] & 0xE0) == 0xE0) { ok = probe_mp3(r, f, 0); if (ok) parse_id3v1(r, f); }
    if (unread()) return r;
    if (!ok) { r.error = "unrecognized_or_corrupt"; r.ok = false; return r; }
    if (r.sample_rate_hz <= 0 || r.sample_rate_hz > 12'288'000 || r.channels <= 0 || r.channels > 32) {
        r.error = "implausible_format"; return r;
    }
    if (want_art) folder_art(r, path);
    r.content_fp = audio_fingerprint(r, f);
    if (unread()) return r;
    r.ok = true;
    return r;
}

} // namespace fidenne
