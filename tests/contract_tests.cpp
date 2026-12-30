// SPDX-License-Identifier: Apache-2.0
// Contract v1.1 golden-vector checks (docs/PROTOCOL.md §5-8, tests/contract/*.json).
// The vectors are the language-neutral contract; this program checks that they are
// internally consistent and recomputes every crypto value, so the Dart and Swift
// readers in the apps can trust the same files. Usage: fidenne-contract-tests <dir>
#include "common/util.hpp"
#include "core/core.hpp"
#include "json.hpp"
#include "utf8proc.h"

#if defined(_WIN32)
#include <winsock2.h>   // C-08: inet_pton on MSVC
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace fidenne;
using json = nlohmann::json;
namespace fs = std::filesystem;

static int g_fail = 0, g_pass = 0;
static void check(bool c, const std::string& what) {
    if (c) { ++g_pass; return; }
    ++g_fail;
    std::printf("FAIL %s\n", what.c_str());
}

namespace {

// ---- small JSON helpers (the vendored json is built with JSON_NOEXCEPTION) ----
std::string str(const json& j, const char* k) {
    return j.is_object() && j.contains(k) && j[k].is_string() ? j[k].get<std::string>() : std::string();
}
bool has_str(const json& j, const char* k) { return j.is_object() && j.contains(k) && j[k].is_string(); }
std::vector<std::string> str_list(const json& j, const char* k) {
    std::vector<std::string> v;
    if (j.is_object() && j.contains(k) && j[k].is_array())
        for (auto& e : j[k]) if (e.is_string()) v.push_back(e.get<std::string>());
    return v;
}
bool in(const std::vector<std::string>& v, const std::string& s) { return std::find(v.begin(), v.end(), s) != v.end(); }
Bytes hexb(const json& j, const char* k) { auto b = from_hex(str(j, k)); return b ? *b : Bytes(); }
Bytes cat(std::initializer_list<Bytes> parts) {
    Bytes o;
    for (auto& p : parts) o.insert(o.end(), p.begin(), p.end());
    return o;
}
Bytes sb(const std::string& s) { return Bytes(s.begin(), s.end()); }

bool load(const fs::path& p, json& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    std::stringstream ss;
    ss << f.rdbuf();
    out = json::parse(ss.str(), nullptr, false);
    return !out.is_discarded();
}

// ---- formats (PROTOCOL.md §5.2) ----
bool is_id26(const std::string& s) {
    if (s.size() != 26) return false;
    for (char c : s) {
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z');
        if (!ok || c == 'i' || c == 'l' || c == 'o' || c == 'u') return false;
    }
    return true;
}
bool is_lower_hex(const std::string& s, size_t n) {
    if (s.size() != n) return false;
    for (char c : s) if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}
// name: valid UTF-8, NFC, 1..max_cp code points, no Cc/Cf/Zl/Zp code point (C0/C1 controls,
// zero-width and bidi format characters, line/paragraph separators).
bool is_name(const std::string& s, size_t max_cp) {
    if (s.empty() || !utf8_valid(s)) return false;
    auto n = utf8_nfc(s);
    if (!n || *n != s) return false;
    size_t cp = utf8_codepoints(s);
    if (cp < 1 || cp > max_cp) return false;
    const auto* p = reinterpret_cast<const utf8proc_uint8_t*>(s.data());
    utf8proc_ssize_t left = utf8proc_ssize_t(s.size());
    while (left > 0) {
        utf8proc_int32_t c = 0;
        utf8proc_ssize_t k = utf8proc_iterate(p, left, &c);
        if (k <= 0) return false;
        utf8proc_category_t cat = utf8proc_category(c);
        if (cat == UTF8PROC_CATEGORY_CC || cat == UTF8PROC_CATEGORY_CF || cat == UTF8PROC_CATEGORY_ZL || cat == UTF8PROC_CATEGORY_ZP) return false;
        p += k;
        left -= k;
    }
    return true;
}
const char* kP256SpkiPrefix = "3059301306072a8648ce3d020106082a8648ce3d03010703420004";
bool is_p256spki(const std::string& v) {
    auto b = base64url_decode(v);
    if (!b || b->size() != 91) return false;
    return to_hex(b->data(), 27) == kP256SpkiPrefix;
}
bool format_ok(const std::string& fmt, const std::string& v) {
    if (fmt.empty()) return true;
    if (fmt == "id26") return is_id26(v);
    if (fmt == "hex64") return is_lower_hex(v, 64);
    if (fmt == "b64url") { auto b = base64url_decode(v); return !v.empty() && b && !b->empty(); }
    if (fmt == "b64url32") { auto b = base64url_decode(v); return b && b->size() == 32; }
    if (fmt == "name") return is_name(v, 64);
    if (fmt == "core_name") return is_name(v, 64) && v.size() <= 63;
    if (fmt == "p256spki") return is_p256spki(v);
    return false;   // unknown format = vector bug
}

// ---- argument schema (PROTOCOL.md §5.2) ----
bool scalar_ok(const json& spec, const json& v) {
    std::string t = str(spec, "type");
    if (t == "str") {
        if (!v.is_string()) return false;
        std::string s = v.get<std::string>();
        size_t maxb = spec.contains("max_bytes") ? spec["max_bytes"].get<size_t>() : 512;
        if (s.size() > maxb) return false;
        if (spec.contains("enum") && !in(str_list(spec, "enum"), s)) return false;
        return format_ok(str(spec, "format"), s);
    }
    if (t == "int") {
        if (!v.is_number_integer()) return false;
        int64_t x = v.get<int64_t>();
        if (spec.contains("min") && x < spec["min"].get<int64_t>()) return false;
        if (spec.contains("max") && x > spec["max"].get<int64_t>()) return false;
        if (spec.contains("not_between") && spec["not_between"].is_array() && spec["not_between"].size() == 2 &&
            x >= spec["not_between"][0].get<int64_t>() && x <= spec["not_between"][1].get<int64_t>()) return false;
        return true;
    }
    if (t == "bool") return v.is_boolean();
    return false;
}

bool arg_ok(const json& spec, const json& v, const json& settings) {
    std::string t = str(spec, "type");
    if (t == "str_list") {
        if (!v.is_array()) return false;
        size_t mn = spec.value("min_items", size_t(0)), mx = spec.value("max_items", size_t(64));
        if (v.size() < mn || v.size() > mx) return false;
        std::set<std::string> seen;
        auto en = str_list(spec, "enum");
        for (auto& e : v) {
            if (!e.is_string()) return false;
            std::string s = e.get<std::string>();
            if (!en.empty() && !in(en, s)) return false;
            if (!seen.insert(s).second) return false;
        }
        return true;
    }
    if (t == "object") {
        if (!v.is_object() || v.empty() || str(spec, "of") != "settings") return false;
        for (auto& [k, x] : v.items()) {
            if (!settings.contains(k)) return false;
            if (!scalar_ok(settings[k], x)) return false;
        }
        return true;
    }
    return scalar_ok(spec, v);
}

bool args_ok(const json& word, const json& args, const json& settings) {
    if (!args.is_object()) return false;
    const json& spec = word["args"];
    for (auto& [k, v] : args.items()) {
        if (!spec.contains(k)) return false;
        if (!arg_ok(spec[k], v, settings)) return false;
    }
    for (auto& [k, s] : spec.items())
        if (s.value("required", false) && !args.contains(k)) return false;
    if (word.contains("one_of")) {
        int n = 0;
        for (auto& k : word["one_of"]) if (k.is_string() && args.contains(k.get<std::string>())) ++n;
        if (n != 1) return false;
    }
    return true;
}

int rank(const std::string& r) {
    if (r == "listener") return 1;
    if (r == "admin") return 2;
    if (r == "owner") return 3;
    return 0;   // none / unauth
}

// ---- code normalisation, as fcc_normalize_pair_code ----
bool normalize_code(const std::string& in, std::string& out) {
    out.clear();
    for (char c : in) {
        if (c == '-' || c == ' ') continue;
        if (c >= 'a' && c <= 'z') c = char(c - 32);
        if (c == 'I' || c == 'L') c = '1';
        if (c == 'O') c = '0';
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z')) || c == 'U') return false;
        out += c;
        if (out.size() > 12) return false;
    }
    return out.size() == 12;
}

// ---- discovery TXT (PROTOCOL.md §8.1) ----
bool txt_values_ok(const json& t) {
    for (const char* k : {"v", "id", "st", "ht"}) if (!has_str(t, k)) return false;
    return str(t, "v") == "1" && is_lower_hex(str(t, "id"), 16) && (str(t, "st") == "unclaimed" || str(t, "st") == "ready") &&
           (str(t, "ht") == "headless" || str(t, "ht") == "app");
}
bool txt_server_may_emit(const json& t) { return t.is_object() && t.size() == 4 && txt_values_ok(t); }
bool txt_client_accepts(const json& t) { return t.is_object() && txt_values_ok(t); }
bool instance_name_ok(const std::string& s) { return format_ok("core_name", s); }

// ---- source keys and connection class (PROTOCOL.md §7.1, §7.3, §7.4) ----
bool parse_ip(const std::string& a, Bytes& out) {
    uint8_t buf[16];
    if (inet_pton(AF_INET, a.c_str(), buf) == 1) { out.assign(buf, buf + 4); return true; }
    if (inet_pton(AF_INET6, a.c_str(), buf) == 1) {
        static const uint8_t mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
        if (std::equal(mapped, mapped + 12, buf)) out.assign(buf + 12, buf + 16);
        else out.assign(buf, buf + 16);
        return true;
    }
    return false;
}
std::string source_key(const std::string& a) {
    Bytes b;
    if (!parse_ip(a, b)) return "";
    return b.size() == 4 ? "v4:" + to_hex(b) : "v6:" + to_hex(b.data(), 8);
}
bool in_prefix(const Bytes& a, const Bytes& net, int bits) {
    if (a.size() != net.size()) return false;
    for (int i = 0; i < bits; ++i) {
        int byte = i / 8, bit = 7 - i % 8;
        if (((a[size_t(byte)] >> bit) & 1) != ((net[size_t(byte)] >> bit) & 1)) return false;
    }
    return true;
}
bool net_has(const Bytes& a, const char* net, int bits) { Bytes n; return parse_ip(net, n) && in_prefix(a, n, bits); }
bool is_ts_range(const Bytes& a) { return net_has(a, "100.64.0.0", 10) || net_has(a, "fd7a:115c:a1e0::", 48); }
bool is_lan_range(const Bytes& a) {
    if (net_has(a, "fd7a:115c:a1e0::", 48)) return false;
    return net_has(a, "10.0.0.0", 8) || net_has(a, "172.16.0.0", 12) || net_has(a, "192.168.0.0", 16) || net_has(a, "fc00::", 7);
}
std::string peer_class(const std::string& listener, const std::string& iface, const std::string& source) {
    Bytes l, r;
    if (!parse_ip(listener, l) || !parse_ip(source, r)) return "other";
    if (is_lan_range(l) && is_lan_range(r)) return "lan";
    if (iface == "tailscale" && is_ts_range(l) && is_ts_range(r)) return "tailscale";
    return "other";
}

// ---- status page routing (PROTOCOL.md §8.2) ----
std::string route(uint8_t first, bool enabled) {
    if (first == 0x16) return "tls";
    return enabled ? "http" : "close";
}
int http_status(const std::string& req, size_t max_head) {
    size_t end = req.find("\r\n\r\n");
    if (end == std::string::npos || end + 4 > max_head) return 400;   // incomplete (timeout) or too large
    size_t eol = req.find("\r\n");
    std::string line = req.substr(0, eol);
    size_t s1 = line.find(' ');
    if (s1 == std::string::npos) return 400;
    size_t s2 = line.find(' ', s1 + 1);
    if (s2 == std::string::npos || line.find(' ', s2 + 1) != std::string::npos) return 400;
    std::string method = line.substr(0, s1), target = line.substr(s1 + 1, s2 - s1 - 1), ver = line.substr(s2 + 1);
    if (method.empty() || target.empty() || target[0] != '/') return 400;
    if (ver != "HTTP/1.1" && ver != "HTTP/1.0") return 400;
    if (method != "GET" && method != "HEAD") return 405;
    std::string path = target.substr(0, target.find('?'));
    if (path != "/" && path != "/status.json") return 404;
    return 200;
}

// ---- event frames (PROTOCOL.md §6) ----
bool event_ok(const json& f, const json& topics) {
    if (!f.is_object() || str(f, "type") != "event" || f.contains("id")) return false;
    std::string t = str(f, "topic");
    if (!topics.contains(t)) return false;
    if (!f.contains("seq") || !f["seq"].is_number_integer() || f["seq"].get<int64_t>() < 1) return false;
    if (!f.contains("lost") || !f["lost"].is_number_integer() || f["lost"].get<int64_t>() < 0) return false;
    if (!f.contains("data") || !f["data"].is_object()) return false;
    const json& spec = topics[t];
    const json& d = f["data"];
    for (auto& k : str_list(spec, "data_keys")) if (!d.contains(k)) return false;
    if (spec.contains("enums"))
        for (auto& [k, vals] : spec["enums"].items()) {
            if (!d.contains(k) || !d[k].is_string()) return false;
            std::vector<std::string> v;
            for (auto& e : vals) v.push_back(e.get<std::string>());
            if (!in(v, d[k].get<std::string>())) return false;
        }
    if (t == "pairing" && str(d, "change") == "requested") {
        for (auto& k : str_list(spec, "requested_keys")) if (!d.contains(k)) return false;
        if (!in(str_list(spec, "peer_classes"), str(d, "peer_class"))) return false;
    }
    if (t == "pairing" && str(d, "change") == "dropped") {
        for (auto& k : str_list(spec, "dropped_keys")) if (!d.contains(k)) return false;
        if (!in(str_list(spec, "dropped_reasons"), str(d, "reason"))) return false;
    }
    if (t == "pairing" && str(d, "change") != "window_opened" && str(d, "change") != "window_closed" && !is_id26(str(d, "request_id"))) return false;
    if (t == "devices" && !is_id26(str(d, "device_id"))) return false;
    return true;
}

bool v1_hello_ok(const json& h) {
    auto nb = base64url_decode(str(h, "nonce"));
    return str(h, "type") == "hello" && str(h, "protocol") == "fidenne-core.1" && is_lower_hex(str(h, "core_id"), 64) && nb && nb->size() == 32;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) { std::fprintf(stderr, "usage: %s <tests/contract dir>\n", argv[0]); return 2; }
#ifdef FIDENNE_CMAKE_VERSION
    check(std::string(fidenne::kVersion) == FIDENNE_CMAKE_VERSION,
          "kVersion matches CMake PROJECT_VERSION");
#endif
    const fs::path dir(argv[1]);
    const std::vector<std::string> expected = {"compat.json", "discovery.json", "events.json", "messages.json", "pairing_vectors.json",
                                               "refusal_codes.json", "status_page.json", "words.json"};
    std::map<std::string, json> doc;
    std::vector<std::string> found;
    std::error_code ec;
    for (auto& e : fs::directory_iterator(dir, ec))
        if (e.path().extension() == ".json") found.push_back(e.path().filename().string());
    std::sort(found.begin(), found.end());
    check(found == expected, "contract dir holds exactly the 8 known vector files");
    for (auto& n : expected) {
        json j;
        bool ok = load(dir / n, j);
        check(ok, n + " parses");
        if (!ok) continue;
        check(str(j, "contract") == "fidenne-core.1" && str(j, "version") == "1.1", n + " header contract/version");
        check(str(j, "kind") + ".json" == n, n + " kind matches file name");
        doc[n] = j;
    }
    if (doc.size() != expected.size()) { std::printf("contract tests: %d passed, %d failed\n", g_pass, g_fail); return 1; }

    // ---- refusal codes ----
    std::vector<std::string> codes;
    std::set<std::string> code_set;
    for (auto& c : doc["refusal_codes.json"]["codes"]) {
        std::string code = str(c, "code"), since = str(c, "since");
        bool shape = !code.empty() && std::all_of(code.begin(), code.end(), [](char ch) { return (ch >= 'a' && ch <= 'z') || ch == '_'; });
        check(shape && (since == "1.0" || since == "1.1") && has_str(c, "meaning"), "refusal code shape: " + code);
        check(code_set.insert(code).second, "refusal code unique: " + code);
        codes.push_back(code);
    }
    // v1.0 codes the server emits today (src/core/*.cpp, src/library/*.cpp) must all be listed.
    for (const char* c : {"bad_request", "unknown_command", "rate_limited", "unauthenticated", "revoked", "busy_session", "not_lan", "pairing_closed",
                          "pairing_locked", "busy", "not_found", "offline", "changed", "too_large", "unsupported", "busy_stream", "busy_transcode"})
        check(code_set.count(c) == 1, std::string("v1 code listed: ") + c);

    // ---- words ----
    const json& W = doc["words.json"];
    const json& settings = W["settings"];
    auto features = str_list(W, "features");
    auto callers = str_list(W, "callers");
    std::map<std::string, json> words;
    for (auto& w : W["words"]) {
        std::string n = str(w, "name"), plane = str(w, "plane"), role = str(w, "min_role");
        check(!n.empty() && words.count(n) == 0, "word unique: " + n);
        words[n] = w;
        check(plane == "pre_auth" || plane == "session", n + " plane");
        check((plane == "pre_auth") == (role == "none") && in(str_list(W, "roles"), role), n + " min_role");
        check(in(features, str(w, "feature")), n + " feature listed");
        check(w.contains("args") && w["args"].is_object() && w.contains("reply_keys") && w["reply_keys"].is_object(), n + " args/reply_keys objects");
        for (auto& [k, s] : w["args"].items()) {
            std::string t = str(s, "type");
            check(t == "str" || t == "int" || t == "bool" || t == "str_list" || t == "object", n + "." + k + " type");
            std::string f = str(s, "format");
            check(f.empty() || f == "id26" || f == "hex64" || f == "b64url" || f == "b64url32" || f == "name" || f == "core_name" || f == "p256spki",
                  n + "." + k + " known format");
        }
        for (auto& c : str_list(w, "refusals")) check(code_set.count(c) == 1, n + " refusal registered: " + c);
        bool is_admin = n.rfind("admin.", 0) == 0;
        check(is_admin == (role == "admin"), n + " admin.* words need role admin, others less");
        if (is_admin) check(str(w, "feature") == "admin.1", n + " under admin.1");
    }
    for (auto& [k, s] : settings.items()) {
        check(s.contains("default_headless") && s.contains("default_app") && s.contains("restart_required"), "setting " + k + " defaults");
        check(scalar_ok(s, s["default_headless"]) && scalar_ok(s, s["default_app"]), "setting " + k + " defaults satisfy their schema");
    }
    auto common_pre = str_list(W["common_refusals"], "pre_auth");
    auto common_ses = str_list(W["common_refusals"], "session");
    auto common_adm = str_list(W["common_refusals"], "admin_role");
    for (auto& c : common_pre) check(code_set.count(c) == 1, "common refusal registered: " + c);
    for (auto& c : common_ses) check(code_set.count(c) == 1, "common refusal registered: " + c);

    // ---- messages ----
    struct Cov { int ok = 0, refused = 0, listener_forbidden = 0; std::set<std::string> codes; };
    std::map<std::string, Cov> cov;
    int idx = 0;
    for (auto& c : doc["messages.json"]["cases"]) {
        ++idx;
        std::string wn = str(c, "word"), as = str(c, "as"), result = str(c, "result"), code = str(c, "code");
        std::string tag = "case " + std::to_string(idx) + " " + wn + " as " + as + " -> " + result + (code.empty() ? "" : "/" + code);
        if (!words.count(wn)) { check(false, tag + ": unknown word"); continue; }
        const json& w = words[wn];
        std::string plane = str(w, "plane");
        check(in(callers, as), tag + ": caller");
        check(result == "ok" || result == "accepted" || result == "refused", tag + ": result");
        check(c.contains("args") && c["args"].is_object(), tag + ": args object");
        const json args = c.contains("args") ? c["args"] : json::object();
        bool schema = args_ok(w, args, settings);
        Cov& cv = cov[wn];
        if (result == "refused") {
            ++cv.refused;
            cv.codes.insert(code);
            check(code_set.count(code) == 1, tag + ": code registered");
            bool allowed = in(str_list(w, "refusals"), code) || in(plane == "pre_auth" ? common_pre : common_ses, code) ||
                           (str(w, "min_role") == "admin" && in(common_adm, code));
            check(allowed, tag + ": code allowed for this word");
            if (as == "listener" && code == "forbidden") ++cv.listener_forbidden;
            {
                // Refusals carry no data, except keys the word lists in refusal_data (optional, PROTOCOL.md 7.1).
                const json rd = w.contains("refusal_data") && w["refusal_data"].contains(code) ? w["refusal_data"][code] : json::object();
                check(c.contains("data") ? !rd.empty() : true, tag + ": refused carries no data unless the word lists refusal_data");
                if (c.contains("data")) {
                    const json& d = c["data"];
                    check(d.is_object() && !rd.empty(), tag + ": refused data only where the word lists refusal_data");
                    if (d.is_object() && !rd.empty()) {
                        check(!d.empty(), tag + ": refused data not empty");
                        for (auto it = d.begin(); it != d.end(); ++it) {
                            check(rd.contains(it.key()), tag + ": refused data key listed: " + it.key());
                            if (!rd.contains(it.key())) continue;
                            const json& spec = rd[it.key()];
                            bool okv = it.value().is_number_integer() && it.value().get<int64_t>() >= spec.value("min", 0) &&
                                       it.value().get<int64_t>() <= spec.value("max", 0);
                            check(okv, tag + ": refused data value in range: " + it.key());
                        }
                    }
                }
            }
        } else {
            check(!c.contains("code"), tag + ": success has no code");
            const json& rk = w["reply_keys"];
            check(rk.contains(result), tag + ": result allowed for word");
            if (rk.contains(result) && c.contains("data")) {
                for (auto& k : rk[result]) {
                    std::string ks = k.get<std::string>();
                    check(c["data"].contains(ks), tag + ": reply has " + ks);
                }
            }
            ++cv.ok;
        }
        // Expected outcome by the check order (PROTOCOL.md §5.2).
        if (plane == "session" && as == "unauth") {
            check(result == "refused" && code == "unauthenticated", tag + ": session word before auth -> unauthenticated");
        } else if (plane == "pre_auth" && as != "unauth") {
            check(result == "refused" && code == "unknown_command", tag + ": pre-auth word in a session -> unknown_command");
        } else if (!schema) {
            check(result == "refused" && code == "bad_request", tag + ": schema violation -> bad_request");
        } else if (plane == "session" && rank(as) < rank(str(w, "min_role"))) {
            check(result == "refused" && code == "forbidden", tag + ": role too low -> forbidden");
        }
        if (c.value("schema_violation", false)) check(!schema, tag + ": marked schema_violation but schema accepts");
        else if (result != "refused" || code != "bad_request") check(schema || (plane == "session" && as == "unauth") || (plane == "pre_auth" && as != "unauth"),
                                                                     tag + ": args satisfy the schema");
    }
    for (auto& [n, w] : words) {
        Cov& cv = cov[n];
        bool reserved = w.value("reserved", false);
        check(reserved || cv.ok > 0, n + ": has a success case");
        check(cv.refused > 0, n + ": has a refusal case");
        for (auto& code : str_list(w, "refusals")) check(cv.codes.count(code) == 1, n + ": case for refusal " + code);
        if (str(w, "min_role") == "admin") check(cv.listener_forbidden > 0, n + ": listener -> forbidden case");
    }

    // ---- pairing vectors ----
    const json& P = doc["pairing_vectors.json"];
    for (auto& v : P["code_normalize"]) {
        std::string out;
        bool ok = normalize_code(str(v, "in"), out);
        if (v["out"].is_null()) check(!ok, "normalize rejects " + str(v, "in"));
        else check(ok && out == str(v, "out"), "normalize " + str(v, "in"));
    }
    for (auto& v : P["pair"]) {
        std::string norm;
        check(normalize_code(str(v, "typed_code"), norm) && norm == str(v, "normalized_code"), str(v, "name") + " code");
        Bytes exp = hexb(v, "exporter_hex"), pub = hexb(v, "device_pub_der_hex");
        check(exp.size() == 32 && pub.size() == 91 && is_lower_hex(str(v, "core_id"), 64) && is_id26(str(v, "device_id")), str(v, "name") + " inputs");
        Bytes pmsg = cat({sb("fidenne-pair-c1"), exp, pub});
        Bytes proof = hmac_sha256(sb(norm), pmsg.data(), pmsg.size());
        check(base64url(proof.data(), proof.size()) == str(v, "proof_b64url"), str(v, "name") + " proof");
        Bytes sm = cat({sb("fidenne-pair-s1"), exp, sb(str(v, "core_id")), sb(str(v, "device_id"))});
        Bytes sp = hmac_sha256(sb(norm), sm.data(), sm.size());
        check(base64url(sp.data(), sp.size()) == str(v, "server_proof_b64url"), str(v, "name") + " server proof");
    }
    std::set<std::string> sas_seen;
    for (auto& v : P["sas"]) {
        std::string n = str(v, "name"), core_id = str(v, "core_id"), device_id = str(v, "device_id");
        Bytes exp = hexb(v, "exporter_hex"), pub = hexb(v, "device_pub_der_hex"), dn = hexb(v, "device_nonce_hex"), cn = hexb(v, "core_nonce_hex");
        check(exp.size() == 32 && dn.size() == 32 && cn.size() == 32 && pub.size() == 91 && is_lower_hex(core_id, 64) && is_id26(device_id), n + " inputs");
        Bytes cm = cat({sb("fidenne-sas-c1"), dn});
        Bytes commit = sha256(cm.data(), cm.size());
        check(base64url(commit.data(), commit.size()) == str(v, "commit_b64url"), n + " commit");
        Bytes km = cat({sb("fidenne-sas-v1"), sb(core_id), pub, dn, cn});
        Bytes key = hmac_sha256(exp, km.data(), km.size());
        check(to_hex(key) == str(v, "sas_key_hex"), n + " sas_key");
        uint64_t x = 0;
        for (int i = 0; i < 8; ++i) x = (x << 8) | key[size_t(i)];
        char buf[8];
        std::snprintf(buf, sizeof buf, "%06u", unsigned(x % 1000000u));
        std::string sas(buf);
        check(sas == str(v, "sas") && sas.size() == 6, n + " sas digits");
        check(str(v, "sas_display") == sas.substr(0, 3) + " " + sas.substr(3), n + " sas display");
        sas_seen.insert(sas);
        Bytes pm = cat({sb("fidenne-pair-s2"), exp, sb(core_id), sb(device_id)});
        Bytes sp = hmac_sha256(key, pm.data(), pm.size());
        check(base64url(sp.data(), sp.size()) == str(v, "server_proof_b64url"), n + " approve server proof");
        check(to_hex(cat({sb("fidenne-pair-r1"), exp, sb(core_id), dn})) == str(v, "request_sig_msg_hex"), n + " request sig message");
        // A different core_nonce (a MITM that chose its own) gives a different SAS key.
        Bytes cn2 = cn;
        cn2[0] ^= 1;
        Bytes km2 = cat({sb("fidenne-sas-v1"), sb(core_id), pub, dn, cn2});
        check(hmac_sha256(exp, km2.data(), km2.size()) != key, n + " core_nonce is bound");
    }
    check(sas_seen.size() == P["sas"].size(), "sas vectors are distinct");
    for (auto& v : P["sas"]) {
        auto pub = base64url(hexb(v, "device_pub_der_hex").data(), hexb(v, "device_pub_der_hex").size());
        check(is_p256spki(pub), str(v, "name") + " device_pub is p256spki");
    }
    // Claim lockout (§7.1): per-source keys and backoff.
    const json& CL = P["claim_lockout"];
    for (auto& c : CL["source_keys"]) check(source_key(str(c, "addr")) == str(c, "key"), "source key " + str(c, "addr"));
    {
        int i = 1;
        for (auto& b : CL["backoff_sec"]) {
            int64_t expect = std::min<int64_t>(int64_t(60) << (i - 1), 900);
            check(b.is_number_integer() && b.get<int64_t>() == expect, "claim backoff lock " + std::to_string(i));
            ++i;
        }
        check(CL.value("fails_per_lock", 0) == 3 && CL.value("global_fail_cap", 0) == 10000, "claim lockout constants");
    }
    // Approval limits (§7.3).
    const json& AL = P["approval_limits"];
    check(AL.value("open_requests_max", 0) == 3 && AL.value("counts_unrevealed", false) && AL.value("reveal_deadline_sec", 0) == 10 &&
              AL.value("per_source_open", 0) == 1 && AL.value("per_source_per_10min", 0) == 6 && AL.value("deny_cooldown_sec", 0) == 600 &&
              AL.value("expiry_sec", 0) == 120,
          "approval limits match PROTOCOL.md §7.3");
    // Connection class (§7.4).
    const json& PC = P["peer_class"];
    for (auto& c : PC["cases"])
        check(peer_class(str(c, "listener"), str(c, "iface"), str(c, "source")) == str(c, "class"),
              "peer_class " + str(c, "listener") + "/" + str(c, "iface") + " <- " + str(c, "source"));
    check(str_list(PC["allowed"], "pair") == std::vector<std::string>{"lan"} && str_list(PC["allowed"], "claim") == std::vector<std::string>{"lan"} &&
              str_list(PC["allowed"], "pair.request") == std::vector<std::string>{"lan", "tailscale"},
          "codes and claim need lan; approval allows lan and tailscale");
    for (auto& c : P["format_cases"]) check(format_ok(str(c, "format"), str(c, "value")) == c.value("valid", false), "format " + str(c, "format") + " case");
    check(str(words["pair.request"]["args"]["device_pub"], "format") == "p256spki", "pair.request device_pub is p256spki");
    check(str(settings["name"], "format") == "core_name", "setting name is core_name (63-byte DNS-SD limit)");

    // ---- events ----
    const json& E = doc["events.json"];
    const json& topics = E["topics"];
    for (auto& [t, s] : topics.items()) check(rank(str(s, "min_role")) >= 1, "topic " + t + " min_role");
    {
        const json& sub = words["events.subscribe"]["args"]["topics"];
        auto en = str_list(sub, "enum");
        std::vector<std::string> names;
        for (auto& [t, s] : topics.items()) names.push_back(t);
        std::sort(en.begin(), en.end());
        check(en == names, "events.subscribe enum equals events.json topics");
    }
    int64_t last_seq = 0;
    for (auto& f : E["frames"]) {
        check(event_ok(f, topics), "event frame valid: " + f.dump().substr(0, 80));
        if (f.contains("seq") && f["seq"].is_number_integer()) { check(f["seq"].get<int64_t>() > last_seq, "event seq increases"); last_seq = f["seq"].get<int64_t>(); }
    }
    for (auto& f : E["invalid_frames"]) check(!event_ok(f["frame"], topics), "event frame rejected: " + str(f, "why"));
    // Enum values are open (§6): these frames are well formed but carry a value v1.1 does not list. A v1.1 Core never
    // emits them (event_ok fails); a client drops and counts them instead of ending the session.
    check(E.contains("unknown_value_frames") && E["unknown_value_frames"].contains("frames") && E["unknown_value_frames"]["frames"].is_array() &&
              E["unknown_value_frames"]["frames"].size() >= 2, "events: unknown_value_frames present");
    if (E.contains("unknown_value_frames") && E["unknown_value_frames"].contains("frames"))
    for (auto& f : E["unknown_value_frames"]["frames"]) {
        const json& fr = f["frame"];
        const bool frame_ok = fr.is_object() && str(fr, "type") == "event" && !fr.contains("id") && topics.contains(str(fr, "topic")) &&
                              fr.contains("seq") && fr["seq"].is_number_integer() && fr["seq"].get<int64_t>() >= 1 && fr.contains("lost") &&
                              fr["lost"].is_number_integer() && fr["lost"].get<int64_t>() >= 0 && fr.contains("data") && fr["data"].is_object();
        check(frame_ok && !event_ok(fr, topics), "unknown enum value, well-formed frame: " + str(f, "why"));
    }

    // ---- discovery ----
    const json& D = doc["discovery.json"];
    check(str(D, "service") == "_fidenne-core._tcp" && D.value("default_port", 0) == 19420, "discovery service/port");
    for (auto& c : D["txt_cases"]) {
        check(txt_server_may_emit(c["txt"]) == c.value("server_may_emit", true), "txt emit: " + c["txt"].dump());
        check(txt_client_accepts(c["txt"]) == c.value("client_accepts", true), "txt accept: " + c["txt"].dump());
    }
    for (auto& c : D["instance_cases"]) check(instance_name_ok(str(c, "name")) == c.value("valid", false), "instance name: " + str(c, "name"));
    for (auto& c : D["pin_cases"]) {
        std::string id = str(c, "txt_id"), full = str(c, "tls_core_id");
        check((full.compare(0, 16, id) == 0) == c.value("connect", false), "pin prefix case");
    }

    // ---- status page ----
    const json& SP = doc["status_page.json"];
    size_t max_head = SP.value("max_head_bytes", size_t(0));
    check(max_head == 4096, "status head limit 4 KiB");
    for (auto& c : SP["first_byte_cases"]) {
        auto b = from_hex(str(c, "first_byte_hex"));
        check(b && b->size() == 1 && route((*b)[0], c.value("enabled", false)) == str(c, "route"), "route " + c.dump());
    }
    for (auto& c : SP["request_cases"]) {
        std::string r = str(c, "request");
        check(http_status(r, max_head) == c.value("status", 0), "status for " + r.substr(0, r.find('\r')));
    }
    const json& SJ = SP["status_json"];
    auto req_keys = str_list(SJ, "required"), states = str_list(SJ, "states"), forb = str_list(SJ, "forbidden_keys"), warns = str_list(SP, "warnings");
    auto status_doc_ok = [&](const json& d) {
        if (!d.is_object()) return false;
        for (auto& k : req_keys) if (!d.contains(k)) return false;
        for (auto& [k, v] : d.items()) if (!in(req_keys, k) || in(forb, k)) return false;
        if (!in(states, str(d, "state")) || str(d, "service") != "fidenne-core") return false;
        if (!d["problems"].is_array()) return false;
        for (auto& p : d["problems"]) if (!p.is_string() || !in(warns, p.get<std::string>())) return false;
        return true;
    };
    for (auto& d : SJ["examples"]) check(status_doc_ok(d), "status.json example valid");
    for (auto& d : SJ["invalid_examples"]) check(!status_doc_ok(d["doc"]), "status.json rejected: " + str(d, "why"));
    for (auto& k : req_keys) check(!in(forb, k), "status key not forbidden: " + k);

    // ---- compat ----
    const json& CP = doc["compat.json"];
    for (auto& h : CP["hellos"]) {
        check(v1_hello_ok(h["hello"]) == h.value("v1_client_accepts", false), "v1 client hello acceptance: " + str(h, "server"));
        if (h["hello"].contains("features"))
            for (auto& f : str_list(h["hello"], "features")) check(in(features, f), "hello feature listed: " + f);
    }
    for (auto& g : CP["client_gating"]) check(in(features, str(g, "feature")), "gating feature listed: " + str(g, "needs"));
    // Additive keys never collide with kept v1 keys, and the v1 reply keys in words.json stay required.
    for (auto& [obj, keys] : CP["additive_keys"].items())
        for (auto& k : keys) check(!in(str_list(CP["v1_keys_kept"], obj.c_str()), k.get<std::string>()), "additive key is new: " + obj + "." + k.get<std::string>());
    for (auto& [obj, wn] : std::map<std::string, std::string>{{"auth.ok", "auth"}, {"core.info", "core.info"}, {"pair.ok", "pair"}}) {
        auto kept = str_list(CP["v1_keys_kept"], obj.c_str());
        auto rk = str_list(words[wn]["reply_keys"], "ok");
        std::sort(kept.begin(), kept.end());
        std::sort(rk.begin(), rk.end());
        check(kept == rk, "v1 reply keys of " + wn + " unchanged");
    }

    std::printf("contract tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
